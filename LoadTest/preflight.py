#!/usr/bin/env python3
# Verify a load-test host is tuned before a run. Every check here corresponds to a limit
# that has silently corrupted a run at least once - see setup/README.md for the symptoms.
#
#   ./preflight.py                 # check this host (client role)
#   ./preflight.py -H <host>       # check a remote host over ssh
#   ./preflight.py -H <host> -r server -p 1884
#
# Exits non-zero if any REQUIRED check fails, so it can gate a run.
#
# Output levels, in decreasing severity:
#   FAIL  a required limit is wrong - fix it before trusting the numbers
#   warn  suspicious but not decisive
#   NOTE  this stand's known, tolerated state; the run is expected to proceed with it.
#         A NOTE is never a reason to reconfigure the host mid-campaign.
import os
import platform
import re
import shutil
import socket
import subprocess
import sys
import tempfile

_SC_RE = re.compile(r'^[0-9]+$')


def usage(argv0):
    sys.stdout.write("Usage: {0} [-H host] [-r client|server] [-p port]\n".format(
        os.path.basename(argv0)))
    sys.exit(0)


def parse_args(argv):
    remote = ""
    role = "client"
    port = ""
    i = 0
    prog = argv[0]
    argv = argv[1:]
    while i < len(argv):
        a = argv[i]
        if a in ("-H", "--host"):
            i += 1
            if i >= len(argv):
                sys.stderr.write("Unknown option: {0}\n".format(a))
                sys.exit(1)
            remote = argv[i]
        elif a in ("-r", "--role"):
            i += 1
            if i >= len(argv):
                sys.stderr.write("Unknown option: {0}\n".format(a))
                sys.exit(1)
            role = argv[i]
        elif a in ("-p", "--port"):
            i += 1
            if i >= len(argv):
                sys.stderr.write("Unknown option: {0}\n".format(a))
                sys.exit(1)
            port = argv[i]
        elif a in ("-h", "--help"):
            usage(prog)
        else:
            sys.stderr.write("Unknown option: {0}\n".format(a))
            sys.exit(1)
        i += 1
    return remote, role, port


SHELL = shutil.which("bash") or "/bin/sh"


def run(cmd):
    if remote:
        arguments = ["ssh", "-o", "ConnectTimeout=10", "-o", "BatchMode=yes",
                     remote, cmd]
        if os.name == "nt":
            # Windows OpenSSH hangs when stdout is an anonymous pipe; capture through a file.
            with tempfile.TemporaryFile() as output:
                subprocess.run(arguments, stdin=subprocess.DEVNULL, stdout=output,
                               stderr=subprocess.DEVNULL)
                output.seek(0)
                return output.read().decode(errors="replace").rstrip("\n")
        r = subprocess.run(arguments, stdin=subprocess.DEVNULL,
                           stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    else:
        r = subprocess.run([SHELL, "-c", cmd],
                           stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    return r.stdout.decode(errors="replace").rstrip("\n")


def freebsd_checks(target_role, target_port):
    global fails
    """FreeBSD counterpart of the Linux checks below, using its sysctl/ifconfig/sockstat."""
    check("kern.maxfiles", run("/sbin/sysctl -n kern.maxfiles"), "2000000")
    check("kern.maxfilesperproc", run("/sbin/sysctl -n kern.maxfilesperproc"), "2000000")
    check("kern.ipc.maxsockets", run("/sbin/sysctl -n kern.ipc.maxsockets"), "2000000")
    check("net.inet.ip.portrange.first", run("/sbin/sysctl -n net.inet.ip.portrange.first"), "10000", "min-note")

    hard = run("sh -c 'ulimit -H -n'")
    if not remote and _SC_RE.match(hard or "") and int(hard) < 2000000:
        note("login shell hard nofile",
             "{0} inherited by this session; re-login to see the host's real limit".format(hard))
    else:
        check("login shell hard nofile", hard, "2000000")

    prof = run("grep -hoE 'ulimit -n [0-9]+' ~/.profile ~/.bashrc ~/.shrc 2>/dev/null | "
               "grep -oE '[0-9]+' | sort -n | head -1")
    if prof and int(prof) < 2000000:
        sys.stdout.write("  FAIL  %-34s %s\n" % (
            "profile ulimit -n",
            "{0} (caps every run; raise it in the login profile)".format(prof)))
        fails += 1
    else:
        sys.stdout.write("  ok    %-34s %s\n" % ("profile ulimit -n", prof if prof else "not set"))

    if target_role == "server":
        busy = run("ps -axo pid=,pcpu=,comm= | awk '$2 + 0 > 10 { printf \"%s %.1f%% %s; \", $1, $2, $3 }'")
        if busy:
            note("processes over 10% CPU", busy.rstrip("; "))
        else:
            sys.stdout.write("  ok    %-34s %s\n" % ("processes over 10% CPU", "none"))
        if target_port:
            listening = run("/usr/bin/sockstat -4 -l 2>/dev/null | awk '$6 ~ /:" + target_port + "$/ { print $6; exit }'")
            info("listen port on :" + target_port, listening if listening else "not listening")
            if not listening:
                sys.stdout.write("  FAIL  %-34s %s\n" % ("broker listening on :" + target_port, "no"))
                fails += 1
        for svc in ["xmq_server", "emqx", "mosquitto"]:
            pid = run("pgrep -x " + svc + " | head -1")
            if pid:
                info(svc + " pid", pid)
    else:
        sec = run("/sbin/ifconfig -a | awk '/inet / && !/127\\.0\\.0\\.1/ { n++ } END { print n + 0 }'")
        info("local IPv4 addresses", (sec if sec else "?") +
             " (need >1 for >64K connections to one broker)")

        first = run("/sbin/sysctl -n net.inet.ip.portrange.first")
        last = run("/sbin/sysctl -n net.inet.ip.portrange.last")
        ports = 0
        if _SC_RE.match(first or "") and _SC_RE.match(last or "") and int(last) >= int(first):
            ports = int(last) - int(first) + 1
        info("net.inet.ip.portrange", (first + " " + last) if first and last else "<empty>")
        check("ports per source address", str(ports), "60000", "min-note")
        if ports > 0 and _SC_RE.match(sec or "") and int(sec) > 0:
            info("max connections to one broker", str(ports * int(sec)))

    phys = run("/sbin/sysctl -n hw.physmem")
    if _SC_RE.match(phys or ""):
        info("MemTotal", "{0} GB".format(round(int(phys) / (1024 ** 3), 1)))
    info("cores", run("/sbin/sysctl -n hw.ncpu"))


def windows_total_memory_gb():
    try:
        import ctypes
        class MEMORYSTATUSEX(ctypes.Structure):
            _fields_ = [
                ("dwLength", ctypes.c_ulong),
                ("dwMemoryLoad", ctypes.c_ulong),
                ("ullTotalPhys", ctypes.c_ulonglong),
                ("ullAvailPhys", ctypes.c_ulonglong),
                ("ullTotalPageFile", ctypes.c_ulonglong),
                ("ullAvailPageFile", ctypes.c_ulonglong),
                ("ullTotalVirtual", ctypes.c_ulonglong),
                ("ullAvailVirtual", ctypes.c_ulonglong),
                ("ullAvailExtendedVirtual", ctypes.c_ulonglong),
            ]
        status = MEMORYSTATUSEX()
        status.dwLength = ctypes.sizeof(status)
        if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(status)):
            return round(status.ullTotalPhys / (1024.0 ** 3), 1)
    except Exception:
        pass
    return 0


def windows_run_program(arguments):
    try:
        result = subprocess.run(arguments, stdout=subprocess.PIPE,
                                stderr=subprocess.DEVNULL)
        return result.returncode, result.stdout.decode(errors="replace")
    except OSError:
        return 127, ""


def windows_checks(target_role, target_port):
    """Windows client checks: addresses, dynamic port range, memory and cores."""
    rc, out = windows_run_program([
        "powershell", "-NoProfile", "-Command",
        "(Get-NetIPAddress -AddressFamily IPv4 | "
        "Where-Object { $_.IPAddress -notlike '127.*' }).Count"])
    local_addresses = "?"
    if rc == 0 and out.strip().isdigit():
        local_addresses = out.strip()
        info("local IPv4 addresses", local_addresses +
             " (need >1 for >64K connections to one broker)")
    else:
        info("local IPv4 addresses", "?")

    rc, out = windows_run_program(["netsh", "int", "ipv4", "show", "dynamicport", "tcp"])
    start = re.search(r"Start Port\s*:\s*([0-9]+)", out, re.IGNORECASE)
    count = re.search(r"Number of Ports\s*:\s*([0-9]+)", out, re.IGNORECASE)
    ports = int(count.group(1)) if count else 0
    if start and count:
        info("dynamic TCP port range", "{0} +{1}".format(start.group(1), count.group(1)))
    else:
        info("dynamic TCP port range", "<empty>")
    check("ports per source address", str(ports), "60000", "min-note")
    if ports > 0 and local_addresses.isdigit() and int(local_addresses) > 0:
        info("max connections to one broker", str(ports * int(local_addresses)))

    if target_role == "server" and target_port:
        try:
            probe = socket.create_connection(("127.0.0.1", int(target_port)), timeout=2)
            probe.close()
            info("listen port on :" + target_port, "listening")
        except (OSError, ValueError):
            sys.stdout.write("  FAIL  %-34s %s\n" % (
                "broker listening on :" + target_port, "no"))
            fails += 1

    mem = windows_total_memory_gb()
    if mem:
        info("MemTotal", "{0} GB".format(mem))
    info("cores", os.cpu_count() or "?")


SC = "/usr/sbin/sysctl"
fails = 0
warns = 0
notes = 0

remote, role, port = parse_args(sys.argv)

label = "{0} [{1}]".format(remote if remote else socket.gethostname(), role)
sys.stdout.write("=== preflight: {0} ===\n".format(label))

target_system = platform.system()
if remote:
    remote_uname = run("uname -s")
    if remote_uname:
        target_system = remote_uname


def check(desc, got, want, mode="min"):
    global fails, warns, notes
    ok = 1
    if mode == "min" or mode == "min-note":
        if _SC_RE.match(got or ""):
            ok = 1 if int(got) >= int(want) else 0
        else:
            ok = 0
    elif mode == "exact":
        ok = 1 if got == want else 0

    if ok:
        sys.stdout.write("  ok    %-34s %s\n" % (desc, got))
    elif mode == "min-note":
        sys.stdout.write("  NOTE  %-34s %s (want min %s) - known state, run proceeds\n" % (
            desc, got if got else "<empty>", want))
        notes += 1
    else:
        sys.stdout.write("  FAIL  %-34s %s (want %s %s)\n" % (
            desc, got if got else "<empty>", mode, want))
        fails += 1


def info(desc, got):
    sys.stdout.write("  --    %-34s %s\n" % (desc, got))


def note(desc, got):
    global warns
    sys.stdout.write("  warn  %-34s %s\n" % (desc, got))
    warns += 1


if target_system == "FreeBSD":
    freebsd_checks(role, port)
    sys.stdout.write("--- {0}: {1} failed, {2} warnings, {3} notes ---\n".format(
        label, fails, warns, notes))
    sys.exit(1 if fails > 0 else 0)

if target_system == "Windows":
    windows_checks(role, port)
    sys.stdout.write("--- {0}: {1} failed, {2} warnings, {3} notes ---\n".format(
        label, fails, warns, notes))
    sys.exit(1 if fails > 0 else 0)

check("fs.nr_open", run(SC + " -n fs.nr_open"), "2000000")
check("fs.file-max", run(SC + " -n fs.file-max"), "2000000")
check("net.core.somaxconn", run(SC + " -n net.core.somaxconn"), "32768")
check("net.ipv4.tcp_max_syn_backlog", run(SC + " -n net.ipv4.tcp_max_syn_backlog"), "16384")
check("tcp_tw_reuse (1, not 2)", run(SC + " -n net.ipv4.tcp_tw_reuse"), "1", "exact")

if run("lsmod | grep -w nf_conntrack"):
    info("nf_conntrack", "loaded - exemption required")
    check("nf_conntrack_max", run(SC + " -n net.netfilter.nf_conntrack_max"), "1000000")
    nt = run("sudo nft list table ip raw 2>/dev/null | grep -c notrack")
    check("NOTRACK rules", nt or "0", "4", "min-note")
else:
    info("nf_conntrack", "not loaded - no exemption needed")

hard = run("bash -lc 'ulimit -Hn'")
if not remote and _SC_RE.match(hard or "") and int(hard) < 2000000:
    note("login shell hard nofile",
         "{0} inherited by this session; re-login (or use -H) to see the host's real "
         "limit".format(hard))
else:
    check("login shell hard nofile", hard, "2000000")

prof = run("grep -hoE 'ulimit -n [0-9]+' ~/.profile ~/.bashrc 2>/dev/null | grep -oE "
           "'[0-9]+' | sort -n | head -1")
if prof and int(prof) < 2000000:
    sys.stdout.write("  FAIL  %-34s %s\n" % (
        "profile ulimit -n",
        "{0} (caps every run; see setup/README.md)".format(prof)))
    fails += 1
else:
    sys.stdout.write("  ok    %-34s %s\n" % (
        "profile ulimit -n", prof if prof else "not set"))

if role == "server":
    # Other work on the broker host steals CPU and cache from the measurement: an orphaned VM
    # (VBoxHeadless) at 25% added about 200 us to Fan-Out latency, the size of a regression being
    # chased. ps %CPU is the average over the process lifetime and misses that; top's second batch
    # sample is the last second.
    busy = run("top -b -n2 -d1 | awk 'BEGIN { n = 0 } /^ *PID/ { n++; next } "
               "n == 2 && $9 + 0 > 10 { printf \"%s %.1f%% %s; \", $1, $9, $12 }'")
    if busy:
        note("processes over 10% CPU", busy.rstrip("; "))
    else:
        sys.stdout.write("  ok    %-34s %s\n" % ("processes over 10% CPU", "none"))
    if port:
        bl = run("ss -ltn | awk '$4 ~ /:" + port + "$/ {print $3; exit}'")
        info("listen backlog on :" + port, bl if bl else "not listening")
        if not bl:
            sys.stdout.write("  FAIL  %-34s %s\n" % (
                "broker listening on :" + port, "no"))
            fails += 1
    for svc in ["xmq_server", "emqx", "mosquitto"]:
        p = run("systemctl show -p MainPID --value " + svc)
        p = p or "0"
        if p == "0":
            p = run("pgrep -x " + svc + " | head -1")
        if p:
            info(svc + " nofile", run(
                "grep 'open files' /proc/" + p + "/limits | awk '{print $4}'"))
else:
    sec = run("ip -4 -o addr show scope global | awk '{print $4}' | grep -c '/'")
    info("local IPv4 addresses", (sec if sec else "?") +
         " (need >1 for >64K connections to one broker)")

    range_ = run(SC + " -n net.ipv4.ip_local_port_range")
    parts = range_.split()
    lo = parts[0] if len(parts) > 0 else ""
    hi = parts[1] if len(parts) > 1 else ""
    ports = 0
    if _SC_RE.match(lo or "") and _SC_RE.match(hi or "") and int(hi) >= int(lo):
        ports = int(hi) - int(lo) + 1
    info("ip_local_port_range", range_ if range_ else "<empty>")
    check("ports per source address", str(ports), "60000", "min-note")
    if ports > 0 and _SC_RE.match(sec or "") and int(sec) > 0:
        info("max connections to one broker", str(ports * int(sec)))
        info("  if SPTK predates the fix", str(ports // 2 * int(sec)) +
             " (connect() reaches one parity)")

mem = run("awk '/MemAvailable/{printf \"%.1f\", $2/1048576}' /proc/meminfo")
info("MemAvailable", "{0} GB".format(mem))
info("cores", run("nproc"))

sys.stdout.write("--- {0}: {1} failed, {2} warnings, {3} notes ---\n".format(
    label, fails, warns, notes))
sys.exit(1 if fails > 0 else 0)
