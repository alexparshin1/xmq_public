#!/usr/bin/env python3
# Runs a scenario set through run_load_test.py, one scenario at a time, and prints the interval p50
# for each plus a summary at the end.
#
# The caller names WHICH scenarios and in WHAT order; this says HOW a set is run. Two rules from
# results/README.md are enforced here rather than left to whoever is running it:
#
#   - the broker is restarted before every scenario (--restart-cmd). A broker still holding the
#     previous scenario's sessions is not the clean broker a record claims to have measured.
#   - a run counts as done only if it printed a result line. An exit code of 0 does not mean a
#     run produced anything: 24 consecutive runs once passed every check and produced nothing.
#   - and the converse, which cost a wrong figure in the 0.9.16 record: a result line does not
#     mean the run finished. A scenario that paces its connections prints a table per phase, so a
#     run that aborts during publishing still leaves the connect tables behind - and they look
#     exactly like a measurement. Both the exit code and how far the run got are checked here.
#
# Everything after -- is passed to run_load_test.py unchanged, so the server host, credentials
# and bind addresses are specified there exactly as for a single run.

import base64
import os
import platform
import re
import shlex
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

import scenario_settings


SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
# --setup-cmd and --restart-cmd are shell command lines, and bash is what they were written for.
# Its path is not /bin/bash everywhere the package installs: FreeBSD puts it in /usr/local/bin.
BASH = shutil.which("bash") or (None if os.name == "nt" else "/bin/sh")

scenario_args = []
restart_cmd = ""
allow_no_stats = 0
stats_host = ""
stats_process = "xmq_server"
output_mode = "runner"
setup_cmd = ""
wait_host = ""
wait_port = "1883"
settle_seconds = 0
out_dir = ""
record = ""
nic = ""
version = ""
broker = "XMQ"
server_note = ""
client_note = ""
notes = []
passthrough = []
scenarios = []
scenario_path = {}

stats_dir = "/tmp/xmq_broker_stats"
# Local pid file for the ssh tail follower. The samples directory above lives on the broker
# host (POSIX); this file lives where the client runs, which on Windows is not /tmp.
stats_follow_pid = os.path.join(tempfile.gettempdir(), "xmq_broker_stats.follow")

summary = []
blocks = []
scenario_times = []
failed = 0
median_reckoned_here = 0
set_started_epoch = 0
set_started_at = ""
set_finished = 0
set_finished_epoch = 0

# Match both the original four columns and the four interval percentiles that follow them.
interval_row = r'^[0-9]+ms[ \t]+[0-9]+[ \t]+[0-9]+us[ \t]+[0-9]+([ \t]+[0-9]+us[ \t]+[0-9]+us[ \t]+[0-9]+us[ \t]+[0-9]+us)?[ \t]*$'
interval_re = re.compile(interval_row)


def usage(stream=None):
    if stream is None:
        stream = sys.stdout
    text = """Usage: {script} [options] --scenario NAME --scenario NAME [-- <run_load_test.py options>]

  --profile NAME            Settings profile from xmq_scn.settings (default: XMQ_SCN_PROFILE or current_profile).
  --scenario NAME           One scenario, repeatable: names the set and its order. A name carries
                            no extension (run_scenario_set adds .scn) and is resolved in
                            ~/.config/xmq/xmq_runner first, then next to this script; a full file
                            name or an absolute path is also accepted.

Options:
  --setup-cmd CMD           Shell command run before the restart, with the scenario's file name
                            in $XMQ_SCENARIO. This is where a scenario that needs the broker
                            configured differently gets it configured: in the standing sets
                            exactly one scenario runs with persistence on, and a set is only
                            worth running unattended if that happens by itself.
  --restart-cmd CMD         Shell command that restarts the broker; run before every scenario,
                            with the scenario's file name in $XMQ_SCENARIO.
                            Omitted, nothing is restarted and each run inherits the state the
                            one before it left - which is not how the recorded sets were measured.
                            Example:
                              --restart-cmd 'ssh bench-host sudo -n systemctl restart xmq_server'
  --stats-host HOST         ssh target where the broker runs. With it, each scenario records the
                            broker's mean and peak CPU and its peak RSS. Without it those columns
                            are empty on the site, which is how every run from 2026-09-09 to
                            2026-09-12 was published: a dash where the rival brokers have numbers.
  --stats-process NAME      Process to sample on that host (default xmq_server). Name it for the
                            broker being measured - mosquitto, emqx, flashmq.
  --settle SECONDS          Wait this many seconds after each scenario before the next (not after
                            the last), so client sockets from the previous scenario leave TIME_WAIT.
  --wait-for HOST[:PORT]    After the restart, wait for this TCP port to accept before running
                            (default port 1883). Without it a scenario can start against a broker
                            that has not finished coming up.
  --output MODE             How the client reports progress: 'runner' (default) writes one
                            machine-readable INTERVAL line per closed interval to the scenario
                            log, for a program watching the run; 'terminal' draws the bar instead.
  --nic IFACE               Client network interface to watch. Its dropped-packet counters are
                            read before and after every scenario and written into the record. A
                            client whose NIC drops received packets reports a latency that is
                            partly its own: the default ring on this hardware is 256 descriptors
                            and overflows under a 100k-connection run. Named explicitly and never
                            guessed - guessing it from the default route is how 50 bench addresses
                            once ended up on a VPN interface.
  --out DIR                 Where per-scenario logs go (default: a dated directory under
                            ~/xmq_runner/results/raw/<XMQ_ENV>/).

Writing the record:
  --record FILE             Also write the run up as a record: a header,
                            a summary of interval p50, then every scenario's own table. The
                            file is rewritten after each scenario, so a series that dies at hour
                            two still leaves the hours before it.
  --version V               Broker version for the record's header. Required with --record: a
                            recorded latency without the version that produced it cannot be
                            reproduced, and none of the broker install scripts pin one.
  --broker NAME             Broker name for the record's Server: line (default: XMQ).
  --server-note TEXT        The record's Host: line - what the broker ran on. A file is only
                            comparable with another whose Host: line is the same, so this is
                            the CPU, the RAM and the kernel, not just a name.
  --client-note TEXT        The record's Client: line (default: this host and the xmq_scn
                            version).
  --note TEXT               A free-text line after the header; repeatable. What was being asked,
                            what was different this time.
  -h, --help                This.

Example - restarting the broker on the server host before each scenario:

  ./run_scenario_set.py --scenario Fan-Out-5-1000-5-250K-5min \
      --restart-cmd 'ssh 10.0.0.1 sudo -n systemctl restart xmq_server' \
      --wait-for 10.0.0.1:1883 -- --skip-ip-setup
""".format(script=os.path.basename(sys.argv[0]))
    stream.write(text)


def die(message):
    sys.stderr.write(message + "\n")
    sys.exit(1)


def parse_args(argv):
    global scenario_args, restart_cmd, allow_no_stats, stats_host, stats_process
    global output_mode, setup_cmd, wait_host, wait_port, settle_seconds
    global out_dir, record, version, broker, server_note, client_note, notes, passthrough, nic

    i = 0
    while i < len(argv):
        arg = argv[i]
        if arg == "--setup-cmd":
            setup_cmd = argv[i + 1]; i += 2
        elif arg == "--scenario":
            if i + 1 >= len(argv):
                die("--scenario needs a name: the scenario to run, without its extension")
            scenario_args.append(argv[i + 1]); i += 2
        elif arg == "--restart-cmd":
            restart_cmd = argv[i + 1]; i += 2
        elif arg == "--allow-no-stats":
            allow_no_stats = 1; i += 1
        elif arg == "--stats-host":
            stats_host = argv[i + 1]; i += 2
        elif arg == "--stats-process":
            stats_process = argv[i + 1]; i += 2
        elif arg == "--wait-for":
            value = argv[i + 1]
            wait_host = value.split(':', 1)[0]
            if ':' in value:
                wait_port = value.rsplit(':', 1)[1]
            i += 2
        elif arg == "--settle":
            try:
                settle_seconds = int(argv[i + 1])
            except (IndexError, ValueError):
                die("--settle needs a number of seconds")
            if settle_seconds < 0:
                die("--settle cannot be negative")
            i += 2
        elif arg == "--nic":
            nic = argv[i + 1]; i += 2
        elif arg == "--output":
            output_mode = argv[i + 1]; i += 2
        elif arg == "--out":
            out_dir = argv[i + 1]; i += 2
        elif arg == "--record":
            record = argv[i + 1]; i += 2
        elif arg == "--version":
            version = argv[i + 1]; i += 2
        elif arg == "--broker":
            broker = argv[i + 1]; i += 2
        elif arg == "--server-note":
            server_note = argv[i + 1]; i += 2
        elif arg == "--client-note":
            client_note = argv[i + 1]; i += 2
        elif arg == "--note":
            notes.append(argv[i + 1]); i += 2
        elif arg in ("-h", "--help"):
            usage()
            sys.exit(0)
        elif arg == "--":
            passthrough = list(argv[i + 1:])
            break
        elif arg.startswith("-"):
            sys.stderr.write("Unknown option: {0}\n".format(arg))
            usage()
            sys.exit(1)
        else:
            sys.stderr.write("Unexpected argument: {0} (name every scenario with --scenario)\n".format(arg))
            usage(sys.stderr)
            sys.exit(1)


def awk_num(value):
    """Awk's numeric conversion of a leading numeric prefix."""
    m = re.match(r'\s*([-+]?(?:[0-9]+\.?[0-9]*|\.[0-9]+)(?:[eE][-+]?[0-9]+)?)', value)
    if not m:
        return 0
    try:
        return float(m.group(1))
    except ValueError:
        return 0


def log_lines(log):
    with open(log, encoding='utf-8', errors='replace') as f:
        return f.read().replace('\r', '\n').split('\n')


def nic_counters_pair():
    parts = nic_counters().split(' ', 1)
    return parts[0], (parts[1] if len(parts) > 1 else '')


def format_elapsed(seconds):
    seconds = int(seconds)
    return "%02d:%02d:%02d" % (seconds // 3600, (seconds % 3600) // 60, seconds % 60)


# rx_fifo_errors and tx_dropped: the counters that say whether the measurement is the broker's
# or the client's own losses.
def nic_counters():
    if not nic:
        return ''
    if os.name == "nt":
        escaped = nic.replace("'", "''")
        ps = ("Get-NetAdapterStatistics -Name '{0}' -ErrorAction SilentlyContinue | "
              "Select-Object -First 1 | ForEach-Object {{ "
              "\"$($_.ReceivedPacketErrors) $($_.OutboundPacketErrors)\" }}").format(escaped)
        try:
            result = subprocess.run(["powershell", "-NoProfile", "-Command", ps],
                                    stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        except OSError:
            return ''
        if result.returncode == 0:
            for line in result.stdout.decode('utf-8', 'replace').splitlines():
                fields = line.split()
                if len(fields) >= 2:
                    return fields[0] + ' ' + fields[1]
        return ''
    if os.path.isfile('/proc/net/dev'):
        want = nic + ':'
        with open('/proc/net/dev', encoding='utf-8', errors='replace') as f:
            for line in f:
                fields = line.split()
                if fields and fields[0] == want:
                    rx = fields[5] if len(fields) > 5 else ''
                    tx = fields[12] if len(fields) > 12 else ''
                    return rx + ' ' + tx
        return ''
    # FreeBSD: netstat -I <nic> -b -n reports Ipkts Ierrs Idrop Ibytes Opkts Oerrs ...
    # The link row is the one with <Link#N>; Idrop and Oerrs are the drop counters.
    try:
        result = subprocess.run(["netstat", "-I", nic, "-b", "-n"],
                                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    except OSError:
        return ''
    if result.returncode != 0:
        return ''
    for line in result.stdout.decode('utf-8', 'replace').splitlines():
        fields = line.split()
        if len(fields) >= 10 and fields[0] == nic and fields[2].startswith('<Link#'):
            return fields[6] + ' ' + fields[9]
    return ''


# How far the run got, from the progress markers: a run that ends at 85% has aborted, whatever
# tables it left. This is what a "did not complete" looks like from outside - the client prints
# 'Not connected' over its own progress bar and exits - and reading the tables alone cannot see it.
# Silent when the run was made without --progress: then only the exit code is left to go on.
def progress_shortfall(log):
    markers = re.findall(r'\([0-9]+/[0-9]+\)', '\n'.join(log_lines(log)))
    if not markers:
        return ''
    m = re.match(r'\((\d+)/(\d+)\)', markers[-1])
    first, second = int(m.group(1)), int(m.group(2))
    if first < second:
        return '{0} of {1}'.format(first, second)
    return ''


# The interval median: the run average is dragged by the ramp-up and the tail-off, and scoring by
# it once voided a day of measurements. xmq_scn prints it itself, as a Median line under the table,
# and that is the number used - one definition, the client's. A client from before that line
# existed gets the old reckoning here, with the first and last row dropped, and says so in its
# fifth field so the record can tell which number it holds.
def summarise(log):
    latency = []
    reported = ""
    for line in log_lines(log):
        # The run prints a table per phase - connecting the publishers, connecting the subscribers,
        # then publishing - and only the last one is the measurement. Starting over at each heading
        # leaves exactly that one: publishing is always last, because it cannot begin until the
        # clients are connected. Before scenarios paced their connections there was only ever one
        # table, and reading them all together gave a median mixed from connect and publish latencies.
        if line.startswith('Scenario:'):
            latency = []
            reported = ""
            continue
        if interval_re.fullmatch(line):
            fields = line.split()
            if len(fields) >= 3:
                latency.append(int(awk_num(fields[2].replace('us', '', 1))))
        # p50 is the sample percentile a report is scored by; Median is the same line in records
        # written before it was renamed, and is still read so an old record keeps its figure.
        m = re.match(r'^p50[ \t]+([0-9]+)us[ \t]*$', line)
        if m:
            reported = m.group(1)
        m = re.match(r'^Median[ \t]+([0-9]+)us[ \t]*$', line)
        if m:
            reported = m.group(1)
    n = len(latency)
    if n == 0:
        return "no-result"
    if reported:
        low = min(latency)
        high = max(latency)
        return "{0} {1} {2} {3} {4}".format(int(reported), n, low, high, "xmq_scn")
    first = 1 if n > 2 else 0
    last = n - 2 if n > 2 else n - 1
    sample = sorted(latency[first:last + 1])
    m = len(sample)
    median = sample[m // 2] if m % 2 else (sample[m // 2 - 1] + sample[m // 2]) // 2
    return "{0} {1} {2} {3} {4}".format(median, m, sample[0], sample[m - 1],
                                       "dropped" if n > 2 else "kept")


# The scenario's own table, with the name the set file calls it by rather than the one the
# scenario file calls itself: a record is read against the previous version's file, and the two
# line up by file name.
def extract_block(log, name):
    # Held and printed at the end, for the same reason the median is taken from the last table only:
    # the phases before publishing have tables of their own, and the measurement is the last one.
    block = []
    started = False
    percentiles = False
    for line in log_lines(log):
        if line.startswith('Scenario:'):
            block = ["Scenario: " + name]
            started = True
            percentiles = False
            continue
        if not started:
            continue
        if re.match(r'^Interval[ \t]+Count', line):
            block.append(line)
            percentiles = False
            continue
        if re.match(r'^Percentiles[ \t]*$', line):
            block.append(line)
            percentiles = True
            continue
        if percentiles and re.match(r'^(p[0-9]+(\.[0-9]+)?|max)[ \t]+[0-9]+(us|ms)$', line):
            block.append(line)
            continue
        if interval_re.fullmatch(line):
            block.append(line)
            continue
        # The summary rows xmq_scn prints under the table: the count the set delivered, then the
        # averages and the p50..p99 columns.
        if re.match(r'^(Total|Average)[ \t]', line):
            block.append(line)
            continue
        # A run that needed auto-reconnect to finish says how often, next to the table it produced.
        if re.match(r'^Reconnects[ \t]', line):
            block.append(line)
            continue
        # The p50 line that follows Average repeats the column above it and is left blank, since the
        # figure is reported separately.
        if re.match(r'^(p50|Median)[ \t]', line):
            block.append("")
            continue
        if len(line) > 0 and not re.search(r'[A-Za-z0-9]', line):
            block.append(line)
    return ''.join(item + '\n' for item in block)


# The broker's memory over the measurement, one row per interval of the latency table: the most it
# held during that interval. xmq_scn prints no times, so the intervals are placed by the end of the
# run - the measurement is the last table, and it ends as the run does - which puts them within the
# few seconds the clients take to disconnect. Nothing is printed without samples or a table.
def memory_block(block_file, samples_file, ended):
    # With --allow-no-stats no samples file is written at all; a missing one means "no samples",
    # not a reason to fail the scenario after the run.
    if not (os.path.isfile(samples_file) and os.path.isfile(block_file)
            and os.path.getsize(samples_file) > 0 and os.path.getsize(block_file) > 0):
        return ''
    cpu = []
    rss = []
    at = []
    with open(samples_file, encoding='utf-8', errors='replace') as f:
        for line in f:
            fields = line.split()
            if len(fields) >= 3:
                cpu.append(awk_num(fields[0]))
                rss.append(awk_num(fields[1]))
                at.append(awk_num(fields[2]))
    rows = []
    with open(block_file, encoding='utf-8', errors='replace') as f:
        for line in f:
            if re.match(r'^[0-9]+ms[ \t]', line):
                fields = line.split()
                if fields:
                    rows.append(int(awk_num(fields[0][:-2])))
    if len(rows) < 2 or not cpu:
        return ''
    step = rows[1] - rows[0]
    start = ended - (rows[-1] + step) / 1000.0
    out = ['', 'Memory', 'Interval            RSS      CPU']
    for row in rows:
        begin = start + row / 1000.0
        end = begin + step / 1000.0
        peak = 0
        csum = 0
        ccount = 0
        for i in range(len(cpu)):
            if begin <= at[i] < end:
                if rss[i] > peak:
                    peak = rss[i]
                csum += cpu[i]
                ccount += 1
        if peak > 0:
            out.append("%-12s %10d Mb %7d%%" % (str(row) + "ms", int(peak / 1024),
                                                int(csum / ccount) if ccount else 0))
    return '\n'.join(out) + '\n'


# The broker's CPU and RSS as the interval table's last columns, rather than a table of their own:
# one row per interval, read alongside the latency it went with.
def add_memory_column(block_file, samples_file, ended):
    memory = memory_block(block_file, samples_file, ended).rstrip('\n')
    if not memory:
        return
    rss_map = {}
    cpu_map = {}
    for line in memory.split('\n'):
        if re.match(r'^[0-9]+ms[ \t]', line):
            fields = re.split(r'[ \t]+', line)
            rss_map[fields[0]] = fields[1] + " " + fields[2]
            cpu_map[fields[0]] = fields[3]
    out = []
    width = 0
    mb = []
    percents = []
    total = 0
    percent_sum = 0
    with open(block_file, encoding='utf-8', errors='replace') as f:
        lines = f.read().splitlines()
    for line in lines:
        if re.match(r'^Interval[ \t]+Count', line):
            width = len(line)
            out.append("%s%11s%8s" % (line, "RSS", "CPU"))
            continue
        if re.match(r'^[0-9]+ms[ \t]+[0-9]+[ \t]+[0-9]+us', line):
            fields = line.split()
            key = fields[0] if fields else ""
            if key in rss_map:
                out.append("%s%11s%8s" % (line, rss_map[key], cpu_map[key]))
                value = awk_num(rss_map[key])
                mb.append(value)
                total += value
                percent = awk_num(cpu_map[key])
                percents.append(percent)
                percent_sum += percent
            else:
                out.append(line)
            continue
        if re.match(r'^─+$', line):
            out.append(line + "───────────" "────────")
            continue
        if re.match(r'^(Total|Average|Median)[ \t]', line) and mb:
            fields = line.split()
            if fields and fields[0] in ("Total", "Average"):
                value = total / len(mb)
                percent = percent_sum / len(mb)
            else:
                sorted_mb = sorted(mb)
                k = len(sorted_mb)
                value = (sorted_mb[k // 2] if k % 2
                         else (sorted_mb[k // 2 - 1] + sorted_mb[k // 2]) / 2)
                sorted_pc = sorted(percents)
                percent = (sorted_pc[k // 2] if k % 2
                           else (sorted_pc[k // 2 - 1] + sorted_pc[k // 2]) / 2)
            out.append("%-*s%11s%8s" % (width, line, "%d Mb" % int(value + 0.5),
                                        "%d%%" % int(percent + 0.5)))
            continue
        out.append(line)
    with open(block_file + '.tmp', 'w', encoding='utf-8', newline='') as f:
        f.write(''.join(item + '\n' for item in out))
    os.replace(block_file + '.tmp', block_file)


# A scenario that did not finish is still a result: the intervals it got through, the broker's CPU
# and memory, and the RSS row by row show where it went wrong - a broker that ran out of memory, or a
# latency that kept growing. Recorded in the same form as a finished one, under a line that says it
# did not finish, so that every file reads alike.
def record_unfinished(name, status, broker_stats):
    if not record:
        return
    text = extract_block(log, name).rstrip('\n')
    out = []
    if not re.search(r'[^\n]', text):
        out.append("Scenario: " + name)
    if text:
        out.append(text)
    out.append("  " + status)
    if broker_stats:
        out.append(broker_stats)
    with open(os.path.join(out_dir, name + '.block'), 'w', encoding='utf-8', newline='') as f:
        f.write('\n'.join(out) + '\n')
    add_memory_column(os.path.join(out_dir, name + '.block'),
                      os.path.join(out_dir, name + '.samples'), run_ended_epoch)
    blocks.append(os.path.join(out_dir, name + '.block'))


# Rewritten from scratch after every scenario, so that a series interrupted at hour two still
# leaves a record of the hours before it.
def write_record():
    global median_reckoned_here
    if not record:
        return 0
    fd, staged = tempfile.mkstemp(prefix=os.path.basename(record) + '.',
                                  dir=os.path.dirname(os.path.abspath(record)))
    with os.fdopen(fd, 'w', encoding='utf-8', newline='') as f:
        f.write("Server:   {0}\n".format(broker))
        f.write("Version:  {0}\n".format(version))
        f.write("Host:     {0}\n".format(server_note or wait_host or "unknown"))
        if client_note:
            client = client_note
        else:
            try:
                p = subprocess.run(["xmq_scn", "--version"], stdout=subprocess.PIPE,
                                   stderr=subprocess.DEVNULL)
                first = p.stdout.decode('utf-8', 'replace').split('\n')[0]
            except OSError:
                first = ""
            client = "{0}, xmq_scn {1}".format(socket.gethostname(), first)
        f.write("Client:   {0}\n".format(client))
        f.write("Started:  {0}\n".format(set_started_at))
        if set_finished:
            f.write("Total execution time: {0}\n".format(
                format_elapsed(set_finished_epoch - set_started_epoch)))
            f.write("Campaign status: {0}\n".format("failed" if failed else "passed"))
        else:
            f.write("Elapsed so far: {0}\n".format(format_elapsed(int(time.time()) - set_started_epoch)))
        if notes:
            f.write("\n")
            for note in notes:
                f.write(note + "\n")
        f.write("\n")
        if restart_cmd:
            f.write("Broker restarted before each scenario.\n")
        else:
            f.write("NOT restarted between scenarios: each ran against the state the one before it left.\n")
        f.write("\n")
        if median_reckoned_here:
            f.write("Summary - interval p50, first and last row dropped:\n")
        else:
            f.write("Summary - interval p50, as xmq_scn reports them:\n")
        f.write("\n")
        # The header is copied rather than computed: it has to match the files already in
        # the earlier hand-written records character for character, and those were laid out by hand.
        f.write("  Scenario                              p50      Samples\n")
        f.write("  " + "─" * 54 + "\n")
        for line in summary:
            parts = line.split('|', 2)
            name = parts[0]
            median = parts[1] if len(parts) > 1 else ""
            samples = parts[2] if len(parts) > 2 else ""
            if not samples:
                f.write("  %-36s %s\n" % (name, median))
            else:
                f.write("  %-36s %8s %9s\n" % (name, median, samples))
        if scenario_times:
            f.write("\n")
            f.write("Scenario execution time (including setup and restart):\n")
            for line in scenario_times:
                parts = line.split('|', 1)
                f.write("  %-36s %s\n" % (parts[0], format_elapsed(parts[1])))
        # Three blank lines after the summary, one between scenarios: the spacing the files in
        # the records already use.
        for i, block in enumerate(blocks):
            if i == 0:
                f.write("\n\n\n")
            else:
                f.write("\n")
            with open(block, encoding='utf-8', errors='replace') as bf:
                f.write(bf.read())
    os.replace(staged, record)
    return 0


# The broker's own cost, sampled from /proc on the host that runs it over ssh. Two functions rather
# than one because the samples have to be taken while the scenario runs and read after it ends.
#
# The sampler reads /proc directly rather than asking ps for %cpu: ps reports an average over the
# whole life of the process, and a broker started before the run and left running after it is not
# the run.
SAMPLER = r"""    # Whatever the last scenario left behind goes first, or two samplers write one file.
    [ -f "$DIR/pid" ] && kill "$(cat "$DIR/pid")" 2>/dev/null
    rm -rf "$DIR"; mkdir -p "$DIR"
    case "$PROCESS" in
      java) pid=$(pgrep -f '^java .*hivemq\.jar' | head -1) ;;
      *)    pid=$(pgrep -x "$PROCESS" | head -1) ;;
    esac
    [ -n "$pid" ] || { echo "no process matching $PROCESS" > "$DIR/error"; exit 0; }
    if [ -r "/proc/$pid/stat" ] && [ -r "/proc/$pid/status" ]; then
      hz=$(getconf CLK_TCK)
      nohup sh -c '
        pid=$1; hz=$2; dir=$3
        prev=$(awk "{print \$14 + \$15}" "/proc/$pid/stat" 2>/dev/null)
        while [ -d "/proc/$pid" ]; do
          sleep 2
          now=$(awk "{print \$14 + \$15}" "/proc/$pid/stat" 2>/dev/null) || break
          [ -n "$now" ] || break
          rss=$(awk "/VmRSS/{print \$2}" "/proc/$pid/status" 2>/dev/null)
          echo "$(( (now - prev) * 100 / hz / 2 )) ${rss:-0} $(date +%s)" >> "$dir/samples"
          prev=$now
        done
      ' _ "$pid" "$hz" "$DIR" >/dev/null 2>&1 &
    else
      nohup sh -c '
        pid=$1; dir=$2
        cpu_time() {
          ps -o time= -p "$pid" 2>/dev/null | awk -F: "{ if (NF==3) print int((\$1*3600+\$2*60+\$3)*1000); else if (NF==2) print int((\$1*60+\$2)*1000); else print int(\$1*1000) }"
        }
        prev=$(cpu_time)
        while kill -0 "$pid" 2>/dev/null; do
          sleep 2
          now=$(cpu_time)
          [ -n "$now" ] || break
          rss=$(ps -o rss= -p "$pid" 2>/dev/null | tr -d " ")
          echo "$(( (now - prev) / 20 )) ${rss:-0} $(date +%s)" >> "$dir/samples"
          prev=$now
        done
      ' _ "$pid" "$DIR" >/dev/null 2>&1 &
    fi
    echo $! > "$DIR/pid"
"""
READER = """    [ -f "$DIR/pid" ] && kill "$(cat "$DIR/pid")" 2>/dev/null
    [ -f "$DIR/samples" ] && cat "$DIR/samples"
    rm -rf "$DIR"
"""

def _follow(pid_file, command, live_samples):
    try:
        with open(live_samples, 'ab') as out:
            extra = {}
            if os.name == "nt":
                extra["creationflags"] = getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0)
            else:
                extra["start_new_session"] = True
            proc = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=out,
                                    stderr=subprocess.DEVNULL, **extra)
        with open(pid_file, 'w') as f:
            f.write(str(proc.pid) + "\n")
    except OSError:
        pass


def _kill_pid(pid_file, group=False):
    try:
        with open(pid_file) as f:
            pid = int(f.read().strip())
        if group and hasattr(os, "killpg"):
            os.killpg(pid, signal.SIGTERM)
        else:
            os.kill(pid, signal.SIGTERM)
    except (OSError, ValueError):
        pass
    try:
        os.remove(pid_file)
    except OSError:
        pass


def remote_script_command(script, environment):
    """Command line that runs a shell script on the broker host without feeding ssh stdin.

    Windows OpenSSH does not forward a pipe/file stdin reliably, so the script travels as a
    base64 argument instead of `sh -s`.
    """
    encoded = base64.b64encode(script.encode('utf-8')).decode('ascii')
    assignments = " ".join("{0}={1}".format(name, shlex.quote(value))
                           for name, value in environment.items())
    return "{0} sh -c \"$(printf '%s' '{1}' | base64 -d)\"".format(assignments, encoded)


def start_broker_stats(live_samples):
    if stats_host:
        command = remote_script_command(SAMPLER, {"PROCESS": stats_process, "DIR": stats_dir})
        try:
            subprocess.run(["ssh", stats_host, command], stdin=subprocess.DEVNULL,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                           check=False)
        except OSError:
            pass
        # The samples are written on the broker host; follow them from here so that whoever watches the
        # run - the runner reads the run directory - sees the broker's figures while it is still running,
        # not only when the scenario ends. The end of the scenario replaces the file with the complete
        # set read over ssh, so a dropped follower costs nothing.
        with open(live_samples, 'wb'):
            pass
        _follow(stats_follow_pid,
                ["ssh", stats_host, "tail -F '{0}/samples' 2>/dev/null".format(stats_dir)],
                live_samples)


# Prints "server CPU" and "server RSS" lines for the scenario's block, or nothing when not sampling.
# The samples themselves - CPU, RSS in kB, time - are kept in $1 for the memory block.
def read_broker_stats(samples_file):
    if stats_host:
        if os.path.isfile(stats_follow_pid):
            _kill_pid(stats_follow_pid)
        command = remote_script_command(READER, {"DIR": stats_dir})
        try:
            with open(samples_file, 'wb') as out:
                subprocess.run(["ssh", stats_host, command], stdin=subprocess.DEVNULL,
                               stdout=out, stderr=subprocess.DEVNULL, check=False)
        except OSError:
            pass
    try:
        with open(samples_file, encoding='utf-8', errors='replace') as f:
            lines = f.read().splitlines()
    except OSError:
        return ''
    total = 0
    peak_cpu = 0
    peak_rss = 0
    n = 0
    for line in lines[1:]:
        # The first sample spans the gap between the sampler starting and the scenario starting, so
        # it covers the connect ramp rather than the measurement. Dropped, like the first row of a
        # result table.
        fields = line.split()
        cpu = awk_num(fields[0]) if fields else 0
        rss = awk_num(fields[1]) if len(fields) > 1 else 0
        total += cpu
        if cpu > peak_cpu:
            peak_cpu = cpu
        if rss > peak_rss:
            peak_rss = rss
        n += 1
    if n == 0:
        return ''
    return ("  server CPU   mean %d%%, peak %d%%\n"
            "  server RSS   %d Mb peak\n" % (int(total / n), int(peak_cpu), int(peak_rss / 1024))).rstrip('\n')


def print_log_tail(log):
    lines = [line for line in log_lines(log)
             if line and not re.search(r'connecting|publishing', line, re.IGNORECASE)]
    for line in lines[-3:]:
        sys.stdout.write("    " + line + "\n")


def xmq_scn_running():
    # pgrep exists on Linux and FreeBSD; /proc is optional on FreeBSD.
    if os.name == "nt":
        try:
            result = subprocess.run(["tasklist", "/FI", "IMAGENAME eq xmq_scn.exe", "/NH"],
                                    stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        except OSError:
            return []
        text = result.stdout.decode('utf-8', 'replace').lower()
        return ["xmq_scn"] if "xmq_scn.exe" in text else []
    try:
        result = subprocess.run(["pgrep", "-x", "xmq_scn"],
                                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    except OSError:
        return []
    return [pid for pid in result.stdout.decode('utf-8', 'replace').split() if pid.isdigit()]


def main():
    global restart_cmd, allow_no_stats, stats_host, stats_process
    global output_mode, setup_cmd, wait_host, wait_port
    global out_dir, record, version, broker, server_note, client_note, notes, passthrough
    global scenarios, scenario_path, failed, median_reckoned_here
    global nic

    # run.log is a file when the runner or agent_run redirects it: line-buffer, or the set's
    # progress appears in 4 KB bursts instead of as it happens, the way bash's echo did.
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
    global set_started_epoch, set_started_at, set_finished, set_finished_epoch
    global run_ended_epoch, log

    try:
        argv = scenario_settings.take_profile_option(sys.argv[1:])
    except ValueError as error:
        die(str(error))
    parse_args(argv)

    if not scenario_args:
        sys.stderr.write("No scenarios given; pass --scenario NAME for each scenario.\n")
        usage(sys.stderr)
        sys.exit(1)
    for name in scenario_args:
        if not name:
            die("--scenario cannot be empty")
        scenarios.append(name if name.endswith('.scn') else name + '.scn')
    if record and not version:
        die("--record needs --version: a recorded figure without the version that produced it cannot be reproduced later.")
    if record and not stats_host and not allow_no_stats:
        die("--record needs --stats-host: every recorded test shows the broker's CPU and memory, and a record without them is one the site would show with dashes.")
    if not scenarios:
        die("No scenarios in --scenario")

    # The user copy shadows the shipped copy; next to this script is where the shipped ones live.
    for scenario in scenarios:
        path = scenario_settings.resolve_scenario(scenario, SCRIPT_DIR)
        if os.path.isfile(path) and os.access(path, os.R_OK):
            scenario_path[scenario] = path
        else:
            die("Missing scenario file: {0} (looked in {1})".format(scenario, path))

    # Two load tests at once measure neither, and both look plausible while they do it. This has
    # happened: a second series started from a stale marker while the first was still running, and
    # the broker refused connections it would otherwise have served.
    running = xmq_scn_running()
    if running:
        sys.stderr.write("xmq_scn is already running - another load test is in progress. Not starting.\n")
        if os.name != "nt":
            try:
                p = subprocess.run(["ps", "-o", "pid,etime,cmd", "-C", "xmq_scn"],
                                   stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
                sys.stderr.write(''.join(p.stdout.decode('utf-8', 'replace').splitlines(True)[:3]))
            except OSError:
                pass
        sys.exit(1)

    if not nic:
        try:
            nic = scenario_settings.target()["nic"]
        except ValueError:
            nic = ""
    if not out_dir:
        out_dir = os.path.join(scenario_settings.raw_dir(), time.strftime("%Y-%m-%d-%H%M"))
    try:
        os.makedirs(out_dir, exist_ok=True)
    except OSError:
        sys.exit(1)

    set_started_epoch = int(time.time())
    set_started_at = time.strftime("%Y-%m-%d %H:%M:%S %Z")
    set_finished = 0

    if not restart_cmd:
        sys.stderr.write("WARNING: no --restart-cmd, so every scenario after the first runs against whatever state the one before it left.\n")

    for scenario_index, scenario in enumerate(scenarios):
        if scenario_index > 0 and settle_seconds:
            sys.stdout.write("=== {0}: waiting {1}s after the previous scenario\n".format(
                time.strftime("%H:%M:%S"), settle_seconds))
            time.sleep(settle_seconds)
        scenario_started_epoch = int(time.time())
        name = scenario[:-4] if scenario.endswith('.scn') else scenario
        log_dir = os.path.join(out_dir, name)
        log = os.path.join(log_dir, name + '.log')
        env = dict(os.environ)
        env['XMQ_SCENARIO'] = scenario

        if setup_cmd:
            sys.stdout.write("=== {0} {1}: setup\n".format(time.strftime("%H:%M:%S"), name))
            # The original eval'd this string: it is shell syntax (quotes, redirections), not an
            # argv list, so it has to go through a shell. bash, not /bin/bash: FreeBSD keeps it in
            # /usr/local/bin, and the script used to run under whatever bash its shebang found.
            if BASH:
                rc = subprocess.call(setup_cmd, shell=True, executable=BASH, env=env)
            else:
                rc = subprocess.call(setup_cmd, shell=True, env=env)
            if rc != 0:
                sys.stderr.write("    setup failed, skipping {0}\n".format(name))
                summary.append(name + "|setup failed")
                scenario_times.append(name + "|" + str(int(time.time()) - scenario_started_epoch))
                write_record()
                failed = 1
                continue

        if restart_cmd:
            sys.stdout.write("=== {0} {1}: restarting the broker\n".format(time.strftime("%H:%M:%S"), name))
            # Same contract as --setup-cmd: the caller supplies a shell command line, which the
            # original handed to eval.
            if BASH:
                rc = subprocess.call(restart_cmd, shell=True, executable=BASH, env=env)
            else:
                rc = subprocess.call(restart_cmd, shell=True, env=env)
            if rc != 0:
                sys.stderr.write("    restart failed, skipping {0}\n".format(name))
                summary.append(name + "|restart failed")
                scenario_times.append(name + "|" + str(int(time.time()) - scenario_started_epoch))
                write_record()
                failed = 1
                continue

        if wait_host:
            up = False
            for _ in range(60):
                try:
                    sock = socket.create_connection((wait_host, int(wait_port)), timeout=2)
                    sock.close()
                    up = True
                    break
                except (OSError, ValueError):
                    time.sleep(1)
            if not up:
                sys.stderr.write("    {0}:{1} never accepted, skipping {2}\n".format(wait_host, wait_port, name))
                summary.append(name + "|broker TCP endpoint unavailable")
                scenario_times.append(name + "|" + str(int(time.time()) - scenario_started_epoch))
                write_record()
                failed = 1
                continue

        sys.stdout.write("=== {0} {1}: running\n".format(time.strftime("%H:%M:%S"), name))
        try:
            os.makedirs(log_dir, exist_ok=True)
        except OSError:
            sys.stderr.write("    cannot create scenario log directory {0}\n".format(log_dir))
            summary.append(name + "|cannot create log directory")
            scenario_times.append(name + "|" + str(int(time.time()) - scenario_started_epoch))
            write_record()
            failed = 1
            continue
        run_started = time.strftime("%Y-%m-%d %H:%M:%S")
        nic_rx_before, nic_tx_before = nic_counters_pair()
        start_broker_stats(os.path.join(out_dir, name + '.samples'))
        # runner: the log carries one INTERVAL line per closed window instead of bar frames, which is
        # what a program watching the run reads. terminal keeps the bar for a person at a terminal.
        # On Stage 2, we started porting client scripts to Python for better Windows compatibility.
        # Use run_load_test.py instead of the old shell script.
        with open(log, 'wb') as out:
            rc = subprocess.call([sys.executable, os.path.join(SCRIPT_DIR, "run_load_test.py"),
                                  "--output", output_mode] + passthrough +
                                 [scenario_path[scenario]], stdout=out, stderr=subprocess.STDOUT)
        run_ended_epoch = int(time.time())
        broker_stats = read_broker_stats(os.path.join(out_dir, name + '.samples'))

        # A machine that slept through part of a run produces a plausible-looking log and a wrong
        # number - or a failure that looks like the broker's. Ask the kernel, not the log.
        try:
            p = subprocess.run(["journalctl", "-k", "--since", run_started, "--no-pager"],
                               stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
            suspended = b"PM: suspend entry" in p.stdout
        except OSError:
            suspended = False
        if suspended:
            sys.stdout.write("=== {0} {1}: INVALID - this machine suspended during the run\n".format(
                time.strftime("%H:%M:%S"), name))
            summary.append(name + "|invalid: client suspended")
            scenario_times.append(name + "|" + str(int(time.time()) - scenario_started_epoch))
            write_record()
            failed = 1
            continue

        # The client's own exit code, which this script used to collect and never look at. The 0.9.16
        # record's 100k/s row was written from a run that exited 1: it aborted at 90% of publishing, and
        # the 450us recorded for it is the connect phase.
        if rc != 0:
            sys.stdout.write("=== {0} {1}: FAILED (exit {2}), see {3}\n".format(
                time.strftime("%H:%M:%S"), name, rc, log))
            print_log_tail(log)
            summary.append(name + "|failed (exit {0})".format(rc))
            record_unfinished(name, "FAILED (exit {0}) - the intervals above are those completed before it stopped".format(rc), broker_stats)
            scenario_times.append(name + "|" + str(int(time.time()) - scenario_started_epoch))
            write_record()
            failed = 1
            continue

        short = progress_shortfall(log)
        if short:
            sys.stdout.write("=== {0} {1}: INCOMPLETE - stopped at {2}, see {3}\n".format(
                time.strftime("%H:%M:%S"), name, short, log))
            summary.append(name + "|incomplete: " + short)
            record_unfinished(name, "INCOMPLETE - stopped at " + short + "; the intervals above are those completed", broker_stats)
            scenario_times.append(name + "|" + str(int(time.time()) - scenario_started_epoch))
            write_record()
            failed = 1
            continue

        fields = summarise(log).split()
        if not fields or fields[0] == 'no-result':
            sys.stdout.write("=== {0} {1}: NO RESULT LINE (exit {2}), see {3}\n".format(
                time.strftime("%H:%M:%S"), name, rc, log))
            print_log_tail(log)
            summary.append(name + "|no result (exit {0})".format(rc))
            record_unfinished(name, "NO RESULT LINE (exit {0}) - the intervals above are those completed".format(rc), broker_stats)
            scenario_times.append(name + "|" + str(int(time.time()) - scenario_started_epoch))
            write_record()
            failed = 1
            continue

        median, samples, low, high, dropped = fields
        note = "(first and last dropped)"
        if dropped == 'kept':
            note = "(too few intervals to drop any)"
        if dropped == 'xmq_scn':
            note = "(as xmq_scn reports it)"
        else:
            median_reckoned_here = 1
        sys.stdout.write("=== {0} {1}: p50 {2}us over {3} samples {4}, range {5}-{6}us\n".format(
            time.strftime("%H:%M:%S"), name, median, samples, note, low, high))
        summary.append("{0}|{1}us|{2}".format(name, median, samples))

        nic_line = ""
        if nic:
            nic_rx_after, nic_tx_after = nic_counters_pair()
            rx_lost = int(awk_num(nic_rx_after or '0')) - int(awk_num(nic_rx_before or '0'))
            tx_lost = int(awk_num(nic_tx_after or '0')) - int(awk_num(nic_tx_before or '0'))
            if rx_lost == 0 and tx_lost == 0:
                nic_line = "  client NIC {0}: no dropped packets during the run".format(nic)
            else:
                nic_line = ("  WARNING: client NIC {0} dropped {1} received and {2} sent packet(s) during this run - part of this latency is the client's own"
                            .format(nic, rx_lost, tx_lost))
                sys.stdout.write("    " + nic_line + "\n")

        block = [extract_block(log, name),
                 "  interval p50 {0}us over {1} samples {2}, range {3}-{4}us".format(
                     median, samples, note, low, high)]
        if broker_stats:
            block.append(broker_stats)
        if nic_line:
            block.append(nic_line)
        block_file = os.path.join(out_dir, name + '.block')
        with open(block_file, 'w', encoding='utf-8', newline='') as f:
            f.write('\n'.join(item.rstrip('\n') for item in block) + '\n')
        add_memory_column(block_file, os.path.join(out_dir, name + '.samples'), run_ended_epoch)
        blocks.append(block_file)
        scenario_times.append(name + "|" + str(int(time.time()) - scenario_started_epoch))
        write_record()

    set_finished_epoch = int(time.time())
    set_finished = 1
    if write_record() != 0:
        sys.exit(1)
    sys.stdout.write("\n")
    sys.stdout.write("  Scenario                              p50      Samples\n")
    sys.stdout.write("  " + "─" * 54 + "\n")
    for line in summary:
        parts = line.split('|', 2)
        name = parts[0]
        median = parts[1] if len(parts) > 1 else ""
        samples = parts[2] if len(parts) > 2 else ""
        sys.stdout.write("  %-36s %8s %9s\n" % (name, median, samples))
    sys.stdout.write("\n")
    sys.stdout.write("Logs: {0}\n".format(out_dir))
    if record:
        sys.stdout.write("Record: {0}\n".format(record))
    sys.stdout.write("Total execution time: {0}\n".format(
        format_elapsed(set_finished_epoch - set_started_epoch)))
    return failed


if __name__ == '__main__':
    sys.exit(main())
