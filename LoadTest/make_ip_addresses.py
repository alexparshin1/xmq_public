#!/usr/bin/env python3
# Adds secondary IP addresses to an interface so xmq_scn can bind clients
# across multiple source IPs (see 1M-Connection-Test-Plan.md, section 3).
#
# Usage:
#   ./make_ip_addresses.py -s 172.31.14 -p 24 -f 150 -c 14
#
# The interface is autodetected when -i is not given: the one already carrying
# an address in the subnet, else the default-route interface (tunnels skipped).
#
# --dry-run prints what would be done without changing anything; pings are
# skipped under --dry-run, so conflicts are not detected.

import argparse
import concurrent.futures
import os
import platform
import shutil
import subprocess
import sys


# FreeBSD keeps these in /sbin, which is not always on a non-root user's PATH.
IFCONFIG = shutil.which("ifconfig") or "/sbin/ifconfig"
ROUTE = shutil.which("route") or "/sbin/route"
PING = shutil.which("ping") or "/sbin/ping"


class _Parser(argparse.ArgumentParser):
    # argparse phrases an unknown flag as "unrecognized arguments: -x";
    # the original script reported it as "Unknown option: -x" followed by the
    # whole option list, not just the one-line usage.
    def error(self, message):
        if message.startswith("unrecognized arguments: "):
            message = message[len("unrecognized arguments: "):]
        sys.stderr.write("Unknown option: {0}\n".format(message))
        self.print_help(sys.stderr)
        sys.exit(1)


def parse_args(argv):
    parser = _Parser(prog=os.path.basename(argv[0]))
    parser.add_argument("-i", "--iface", metavar="IFACE", default="",
                        help="Interface to add addresses to "
                             "(default: autodetect via default route).")
    parser.add_argument("-s", "--subnet", metavar="SUBNET", default="10.0.1",
                        help="Subnet, first three octets (default: 10.0.1).")
    parser.add_argument("-p", "--prefix-len", "--prefix", metavar="PREFIX_LEN",
                        type=int, default=24,
                        help="CIDR prefix length (default: 24).")
    parser.add_argument("-f", "--first", metavar="FIRST", type=int, default=101,
                        help="First host octet (default: 101).")
    parser.add_argument("-c", "--count", metavar="COUNT", type=int, default=14,
                        help="Number of addresses to add (default: 14).")
    parser.add_argument("-v", "--verbose", action="store_true",
                        help="Print each address as it is added or found already "
                             "present (default: just the summary line).")
    parser.add_argument("--dry-run", action="store_true",
                        help="Print what would be done without changing anything. "
                             "Pings are skipped, so conflicts are not detected.")
    return parser.parse_args(argv[1:])


def _run(cmd_list):
    # A program that is not installed is reported the way the shell reports it: a
    # missing sudo used to fail with a message, and it must not fail silently here.
    try:
        r = subprocess.run(cmd_list, check=False, capture_output=True,
                           text=True, encoding="utf-8", shell=False)
        return r.returncode, r.stdout, r.stderr
    except FileNotFoundError:
        return 127, "", "{0}: command not found\n".format(cmd_list[0])
    except OSError as error:
        return 126, "", "{0}: {1}\n".format(cmd_list[0], error)


# --- Linux backend -----------------------------------------------------------

def _autodetect_iface_linux(subnet):
    # The interface that already holds an address in this subnet, before anything
    # else. With a VPN up the default route is a tunnel, and the addresses would
    # be unreachable from the LAN.
    prefix = subnet + "."
    rc, out, _ = _run(["ip", "-o", "-4", "addr", "show"])
    if rc == 0:
        for line in out.splitlines():
            fields = line.split()
            if len(fields) >= 4 and fields[2] == "inet":
                if fields[3].split("/")[0].startswith(prefix):
                    return fields[1]
    # Nothing on this subnet yet, so fall back to the default route - skipping
    # tunnels, which are never what is wanted here.
    rc, out, _ = _run(["ip", "-o", "-4", "route", "show", "to", "default"])
    if rc == 0:
        for line in out.splitlines():
            fields = line.split()
            if len(fields) >= 5 and fields[3] == "dev":
                iface = fields[4]
                if not iface.startswith(("tun", "tap", "ppp", "wg")):
                    return iface
    return ""


def _existing_addrs_linux(iface):
    rc, out, _ = _run(["ip", "-4", "-o", "addr", "show", "dev", iface])
    if rc != 0:
        return set()
    addrs = set()
    for line in out.splitlines():
        fields = line.split()
        if len(fields) >= 4 and fields[2] == "inet":
            addrs.add(fields[3].split("/")[0])
    return addrs


def _is_root():
    try:
        return os.geteuid() == 0
    except AttributeError:
        return False


def _ping(ip):
    rc, _, _ = _run(["ping", "-c", "1", "-W", "1", ip])
    return rc == 0


def run_linux(args):
    subnet, prefix = args.subnet, args.prefix_len
    first, count = args.first, args.count
    verbose, dry_run = args.verbose, args.dry_run

    iface = args.iface
    if not iface:
        iface = _autodetect_iface_linux(subnet)
        if not iface:
            sys.stderr.write(
                "Could not autodetect an interface for {0}.0/{1}; "
                "pass -i <iface>\n".format(subnet, prefix))
            sys.exit(1)

    last = first + count - 1
    sys.stdout.write(
        "Adding or verifying {0} addresses {1}.{2}-{3}/{4} to {5}..\n".format(
            count, subnet, first, last, prefix, iface))

    existing = _existing_addrs_linux(iface)
    conflicts = []

    # Ping every missing address up front, in parallel. An address already
    # leased to another live host on the LAN will silently blackhole any
    # connection that binds to it here, so skip rather than add on top of a
    # device that is already answering.
    ping_results = {}
    if not dry_run:
        with concurrent.futures.ThreadPoolExecutor() as pool:
            futures = {
                i: pool.submit(_ping, "{0}.{1}".format(subnet, i))
                for i in range(first, last + 1)
                if "{0}.{1}".format(subnet, i) not in existing
            }
            for i, fut in futures.items():
                ping_results[i] = fut.result()

    for i in range(first, last + 1):
        ip = "{0}.{1}".format(subnet, i)
        ip_addr = "{0}/{1}".format(ip, prefix)
        if ip in existing:
            if verbose:
                sys.stdout.write(
                    "  {0} already present on {1}, skipping\n".format(
                        ip_addr, iface))
            continue
        if not dry_run and ping_results.get(i, False):
            sys.stderr.write(
                "  WARNING: {0} already answers on the network "
                "(in use by another host) - skipping\n".format(ip))
            conflicts.append(ip)
            continue
        if dry_run:
            sys.stdout.write(
                "would run: ip addr add {0} dev {1}\n".format(ip_addr, iface))
        else:
            cmd = ["ip", "addr", "add", ip_addr, "dev", iface]
            if not _is_root():
                cmd = ["sudo"] + cmd
            rc, _, err = _run(cmd)
            if rc != 0:
                sys.stderr.write(err)
                sys.exit(rc)
        if verbose:
            sys.stdout.write("  added {0}\n".format(ip_addr))

    if conflicts:
        sys.stderr.write(
            "Skipped {0} address(es) already in use by other hosts: {1}\n".format(
                len(conflicts), " ".join(conflicts)))


# --- FreeBSD backend ---------------------------------------------------------

def _autodetect_iface_freebsd(subnet):
    prefix = subnet + "."
    rc, out, _ = _run([IFCONFIG, "-l"])
    if rc == 0:
        for iface in out.split():
            rc2, out2, _ = _run([IFCONFIG, iface])
            if rc2 != 0:
                continue
            for line in out2.splitlines():
                fields = line.split()
                if len(fields) >= 2 and fields[0] == "inet" and fields[1].startswith(prefix):
                    return iface
    rc, out, _ = _run([ROUTE, "-n", "get", "default"])
    if rc == 0:
        for line in out.splitlines():
            text = line.strip()
            if text.startswith("interface:"):
                iface = text.split(":", 1)[1].strip()
                if iface and not iface.startswith(("tun", "tap", "ppp", "wg")):
                    return iface
    return ""


def _existing_addrs_freebsd(iface):
    rc, out, _ = _run([IFCONFIG, iface])
    if rc != 0:
        return set()
    addrs = set()
    for line in out.splitlines():
        fields = line.split()
        for index, field in enumerate(fields[:-1]):
            if field == "inet":
                addrs.add(fields[index + 1].split("/")[0])
    return addrs


def _ping_freebsd(ip):
    rc, _, _ = _run([PING, "-c", "1", "-W", "1000", ip])
    return rc == 0


def run_freebsd(args):
    subnet, prefix = args.subnet, args.prefix_len
    first, count = args.first, args.count
    verbose, dry_run = args.verbose, args.dry_run

    iface = args.iface
    if not iface:
        iface = _autodetect_iface_freebsd(subnet)
        if not iface:
            sys.stderr.write(
                "Could not autodetect an interface for {0}.0/{1}; "
                "pass -i <iface>\n".format(subnet, prefix))
            sys.exit(1)

    last = first + count - 1
    sys.stdout.write(
        "Adding or verifying {0} addresses {1}.{2}-{3}/{4} to {5}..\n".format(
            count, subnet, first, last, prefix, iface))

    existing = _existing_addrs_freebsd(iface)
    conflicts = []

    ping_results = {}
    if not dry_run:
        with concurrent.futures.ThreadPoolExecutor() as pool:
            futures = {
                i: pool.submit(_ping_freebsd, "{0}.{1}".format(subnet, i))
                for i in range(first, last + 1)
                if "{0}.{1}".format(subnet, i) not in existing
            }
            for i, fut in futures.items():
                ping_results[i] = fut.result()

    for i in range(first, last + 1):
        ip = "{0}.{1}".format(subnet, i)
        ip_addr = "{0}/{1}".format(ip, prefix)
        if ip in existing:
            if verbose:
                sys.stdout.write(
                    "  {0} already present on {1}, skipping\n".format(
                        ip_addr, iface))
            continue
        if not dry_run and ping_results.get(i, False):
            sys.stderr.write(
                "  WARNING: {0} already answers on the network "
                "(in use by another host) - skipping\n".format(ip))
            conflicts.append(ip)
            continue
        if dry_run:
            sys.stdout.write(
                "would run: ifconfig {0} inet {1} alias\n".format(iface, ip_addr))
        else:
            cmd = [IFCONFIG, iface, "inet", ip_addr, "alias"]
            if not _is_root():
                cmd = ["sudo"] + cmd
            rc, _, err = _run(cmd)
            if rc != 0:
                sys.stderr.write(err)
                sys.exit(rc)
        if verbose:
            sys.stdout.write("  added {0}\n".format(ip_addr))

    if conflicts:
        sys.stderr.write(
            "Skipped {0} address(es) already in use by other hosts: {1}\n".format(
                len(conflicts), " ".join(conflicts)))


# --- Windows backend (requires owner verification on Windows) ----------------

def _prefix_to_mask(prefix):
    if prefix <= 0:
        return "0.0.0.0"
    if prefix >= 32:
        return "255.255.255.255"
    mask = (0xFFFFFFFF << (32 - prefix)) & 0xFFFFFFFF
    return "{0}.{1}.{2}.{3}".format(
        (mask >> 24) & 0xFF, (mask >> 16) & 0xFF,
        (mask >> 8) & 0xFF, mask & 0xFF)


def _autodetect_iface_windows(subnet):
    prefix = subnet + "."
    rc, out, _ = _run(["powershell", "-NoProfile", "-Command",
                       'Get-NetIPAddress -AddressFamily IPv4 | '
                       'ForEach-Object { "$($_.IPAddress),$($_.InterfaceAlias)" }'])
    if rc == 0:
        for line in out.splitlines():
            parts = line.strip().split(",", 1)
            if len(parts) == 2 and parts[0].startswith(prefix):
                return parts[1]
    rc, out, _ = _run(["powershell", "-NoProfile", "-Command",
                       'Get-NetRoute -DestinationPrefix 0.0.0.0/0 | '
                       'ForEach-Object { $_.InterfaceAlias }'])
    if rc == 0:
        for line in out.splitlines():
            iface = line.strip()
            if iface and not iface.startswith(("tun", "tap", "ppp", "wg")):
                return iface
    return ""


def _existing_addrs_windows(iface):
    ps = ("Get-NetIPAddress -InterfaceAlias '{0}' -AddressFamily IPv4 | "
          "ForEach-Object {{ $_.IPAddress }}").format(iface)
    rc, out, _ = _run(["powershell", "-NoProfile", "-Command", ps])
    if rc != 0:
        return set()
    return set(line.strip() for line in out.splitlines() if line.strip())


def _ping_windows(ip):
    rc, _, _ = _run(["ping", "-n", "1", "-w", "1000", ip])
    return rc == 0


def run_windows(args):
    subnet, prefix = args.subnet, args.prefix_len
    first, count = args.first, args.count
    verbose, dry_run = args.verbose, args.dry_run
    mask = _prefix_to_mask(prefix)

    iface = args.iface
    if not iface:
        iface = _autodetect_iface_windows(subnet)
        if not iface:
            sys.stderr.write(
                "Could not autodetect an interface for {0}.0/{1}; "
                "pass -i <iface>\n".format(subnet, prefix))
            sys.exit(1)

    last = first + count - 1
    sys.stdout.write(
        "Adding or verifying {0} addresses {1}.{2}-{3}/{4} to {5}..\n".format(
            count, subnet, first, last, prefix, iface))

    existing = _existing_addrs_windows(iface)
    conflicts = []

    ping_results = {}
    if not dry_run:
        with concurrent.futures.ThreadPoolExecutor() as pool:
            futures = {
                i: pool.submit(_ping_windows, "{0}.{1}".format(subnet, i))
                for i in range(first, last + 1)
                if "{0}.{1}".format(subnet, i) not in existing
            }
            for i, fut in futures.items():
                ping_results[i] = fut.result()

    for i in range(first, last + 1):
        ip = "{0}.{1}".format(subnet, i)
        ip_addr = "{0}/{1}".format(ip, prefix)
        if ip in existing:
            if verbose:
                sys.stdout.write(
                    "  {0} already present on {1}, skipping\n".format(
                        ip_addr, iface))
            continue
        if not dry_run and ping_results.get(i, False):
            sys.stderr.write(
                "  WARNING: {0} already answers on the network "
                "(in use by another host) - skipping\n".format(ip))
            conflicts.append(ip)
            continue
        if dry_run:
            sys.stdout.write(
                'would run: netsh interface ipv4 add address "{0}" {1} {2}\n'.format(
                    iface, ip, mask))
        else:
            rc, _, err = _run(["netsh", "interface", "ipv4", "add", "address",
                               iface, ip, mask])
            if rc != 0:
                sys.stderr.write(err)
                sys.exit(rc)
        if verbose:
            sys.stdout.write("  added {0}\n".format(ip_addr))

    if conflicts:
        sys.stderr.write(
            "Skipped {0} address(es) already in use by other hosts: {1}\n".format(
                len(conflicts), " ".join(conflicts)))


def existing_addresses(iface=None, subnet=""):
    """Return the set of IPv4 addresses (dotted strings) currently configured,
    optionally filtered to the given subnet. With iface given, only that
    interface is read; with iface None, every interface is read (matching
    `ip -4 -o addr show`), which is what a "is this address configured?" check
    wants - the address may sit on any interface."""
    system = platform.system()
    if system == "Linux":
        if iface:
            addrs = _existing_addrs_linux(iface)
        else:
            rc, out, _ = _run(["ip", "-4", "-o", "addr", "show"])
            addrs = set()
            if rc == 0:
                for line in out.splitlines():
                    fields = line.split()
                    if len(fields) >= 4 and fields[2] == "inet":
                        addrs.add(fields[3].split("/")[0])
    elif system == "Windows":
        if iface:
            addrs = _existing_addrs_windows(iface)
        else:
            rc, out, _ = _run(["powershell", "-NoProfile", "-Command",
                               "Get-NetIPAddress -AddressFamily IPv4 | "
                               "ForEach-Object { $_.IPAddress }"])
            addrs = set()
            if rc == 0:
                addrs = set(line.strip() for line in out.splitlines() if line.strip())
    elif system == "FreeBSD":
        if iface:
            addrs = _existing_addrs_freebsd(iface)
        else:
            addrs = set()
            rc, out, _ = _run([IFCONFIG, "-l"])
            if rc == 0:
                for name in out.split():
                    addrs |= _existing_addrs_freebsd(name)
    else:
        return set()
    if subnet:
        prefix = subnet + "."
        addrs = {a for a in addrs if a.startswith(prefix)}
    return addrs


def main():
    args = parse_args(sys.argv)
    system = platform.system()
    if system == "Linux":
        run_linux(args)
    elif system == "FreeBSD":
        run_freebsd(args)
    elif system == "Windows":
        run_windows(args)
    else:
        sys.stderr.write("Unsupported platform: {0}\n".format(system))
        sys.exit(1)
    sys.exit(0)


if __name__ == "__main__":
    main()
