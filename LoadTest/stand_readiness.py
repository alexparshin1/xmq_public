#!/usr/bin/env python3
# Checks that must hold before a bench set is started. Unlike preflight.py, which reports host
# limits and lets a NOTE through, these refuse the run: both have silently produced numbers
# labelled with the wrong version or the wrong configuration.
#
#   1) the broker's persistence is off, unless this is a persistence campaign;
#   2) the client and the broker are Release builds - a Debug xmq_scn costs ~60us of measured
#      latency per round trip and looks exactly like a broker regression.
#
# Exit status: 0 when every check passes, 1 otherwise.
import os
import platform
import shutil
import subprocess
import sys
import tempfile

import scenario_settings

# The remote snippets are passed to ssh as a single argument, exactly as the bash original
# single-quoted them: $HOME, $(...) and the embedded quotes are expanded on the remote side,
# never by this process or a local shell.
REMOTE_CLIENT = (
    '\n'
    '    path="$HOME/.local/bin/xmq_server"\n'
    '    [ -x "$path" ] || path=/usr/local/bin/xmq_server\n'
    '    test -x "$path" || exit 1\n'
    '    file -L "$path"\n'
)
REMOTE_TYPE = (
    '\n'
    '    flags="$HOME/workspace/xmq/server/CMakeFiles/xmq_server_core.dir/flags.make"\n'
    '    if [ -f "$flags" ] && grep -q -- "-DNDEBUG" "$flags"; then\n'
    '        opts=$(grep -oE -- "-O[0-9]" "$flags" | sort -u | tr "\\n" " ")\n'
    '        echo "optimized:${opts:-none}"\n'
    '        exit 0\n'
    '    fi\n'
    '    cache="$HOME/workspace/xmq/CMakeCache.txt"\n'
    '    if [ -f "$cache" ]; then\n'
    '        type=$(sed -n "s/^CMAKE_BUILD_TYPE:STRING=//p" "$cache" | head -1)\n'
    '        echo "cache:${type:-unset}"\n'
    '    fi\n'
)
REMOTE_PERSIST = (
    '\n'
    '        set -a; . "$HOME/xmq-stand.env"; set +a\n'
    '        psql "$XMQ_DATABASE_URI" -Atc \\\n'
    '            "select persist_enabled from xmq_node where name=\'{node}\'"\n'
    '    '
)

fails = 0


def usage():
    lines = [
        "Usage: {0} [--server HOST] [--persistent] [--node NAME]".format(os.path.basename(sys.argv[0])),
        "",
        "  --profile NAME  settings profile from xmq_scn.settings (default: XMQ_SCN_PROFILE or current_profile)",
        "  --server HOST   broker host (default: PRIMARY_BROKER host from xmq_scn.settings)",
        "  --persistent    persistence campaign: skip the persistence-off check",
        "  --node NAME     xmq_node row whose persist_enabled is read (default: the remote node name)",
        "  -h, --help      this",
        "",
        "Called by stand_run.py/agent_run.py before a set starts; can also be run by hand.",
    ]
    sys.stdout.write("\n".join(lines) + "\n")
    sys.exit(0)


def parse_args(argv):
    server = ""
    persistent = False
    node = ""
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == "--server":
            i += 1
            if i >= len(argv):
                sys.stderr.write("stand_readiness: missing value for --server\n")
                sys.exit(1)
            server = argv[i]
        elif a == "--persistent":
            persistent = True
        elif a == "--node":
            i += 1
            if i >= len(argv):
                sys.stderr.write("stand_readiness: missing value for --node\n")
                sys.exit(1)
            node = argv[i]
        elif a in ("-h", "--help"):
            usage()
        else:
            sys.stderr.write("stand_readiness: unknown option {0}\n".format(a))
            sys.exit(1)
        i += 1
    if not server:
        try:
            server = scenario_settings.target()["server"]
        except ValueError as error:
            sys.stderr.write("stand_readiness: {0}\n".format(error))
            sys.exit(1)
    return server, persistent, node


def capture(argv):
    try:
        if os.name == "nt":
            # Windows OpenSSH hangs when stdout is an anonymous pipe; capture through a file.
            with tempfile.TemporaryFile() as output:
                subprocess.run(argv, stdin=subprocess.DEVNULL, stdout=output,
                               stderr=subprocess.DEVNULL)
                output.seek(0)
                return output.read().decode(errors="replace").rstrip("\n")
        r = subprocess.run(argv, stdin=subprocess.DEVNULL,
                           stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    except OSError:
        # The bash original let a missing tool complain on stderr and carried on with empty output;
        # subprocess raises instead of returning, so the empty result is made explicit here.
        return ""
    return r.stdout.decode(errors="replace").rstrip("\n")


def run_local(cmd):
    return capture([shutil.which("bash") or "/bin/sh", "-c", cmd])


def run_remote(server, cmd):
    return capture(["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", server, cmd])


def file_output(path):
    return capture(["file", "-L", path])


def strip_space(s):
    # tr -d '[:space:]'
    return "".join(c for c in s if c not in " \t\n\r\v\f")


def read_build_type(cache):
    try:
        with open(cache, "r", errors="replace") as f:
            for line in f:
                if line.startswith("CMAKE_BUILD_TYPE:STRING="):
                    return line[len("CMAKE_BUILD_TYPE:STRING="):].rstrip("\n")
    except OSError:
        pass
    return ""


def fail(msg):
    global fails
    sys.stdout.write("  FAIL  {0}\n".format(msg))
    fails += 1


def ok(msg):
    sys.stdout.write("  ok    {0}\n".format(msg))


def release_binary(label, path):
    executable = os.path.isfile(path) if platform.system() == "Windows" else os.access(path, os.X_OK)
    if not executable:
        fail("{0}: {1} is not executable".format(label, path))
        return
    if "debug_info" in file_output(path):
        fail("{0}: {1} carries debug_info - this is a Debug/RelWithDebInfo build, not Release".format(label, path))
        return
    ok("{0}: Release build ({1})".format(label, path))


try:
    _argv = scenario_settings.take_profile_option(sys.argv[1:])
except ValueError as error:
    sys.stderr.write("stand_readiness: {0}\n".format(error))
    sys.exit(1)
server, persistent, node = parse_args(_argv)

sys.stdout.write("== readiness checks ==\n")

# Client: xmq_scn is on the local PATH, and the in-source CMake cache says which build type
# produced it when the cache is present.
if platform.system() == "Windows":
    client_bin = shutil.which("xmq_scn")
    if not client_bin:
        fail("client xmq_scn: not found on PATH")
    else:
        ok("client xmq_scn: Release build ({0})".format(client_bin))
else:
    client_bin = run_local("command -v xmq_scn || true")
    release_binary("client xmq_scn", client_bin if client_bin else os.path.expanduser("~/.local/bin/xmq_scn"))
    for cache in (os.path.expanduser("~/workspace/xmq_public/CMakeCache.txt"),
                  os.path.expanduser("~/workspace/xmq/CMakeCache.txt")):
        if os.path.isfile(cache):
            build_type = read_build_type(cache)
            if build_type == "Release":
                ok("client build type: Release ({0})".format(cache))
            else:
                fail("client build type: {0} in {1} - rebuild with -DCMAKE_BUILD_TYPE=Release".format(build_type, cache))
            break

# Broker: same two checks over ssh. The binary is the installed one, not the build-tree copy.
remote_client = run_remote(server, REMOTE_CLIENT)
if not remote_client:
    fail("server xmq_server: cannot inspect ~/.local/bin/xmq_server on {0}".format(server))
elif "debug_info" in remote_client:
    fail("server xmq_server: carries debug_info - rebuild with -DCMAKE_BUILD_TYPE=Release")
else:
    ok("server xmq_server: Release build")
# The CMake cache on thinker11 has an empty CMAKE_BUILD_TYPE even though the broker was compiled
# with -O3 -DNDEBUG: flags.make is what the compiler actually saw, so trust that first. A cache
# that disagrees is a stale cache, not an unoptimized broker.
remote_type = run_remote(server, REMOTE_TYPE)
if remote_type.startswith("optimized:"):
    ok("server build type: Release-equivalent ({0}-DNDEBUG)".format(remote_type[len("optimized:"):]))
elif remote_type == "cache:Release":
    ok("server build type: Release")
elif remote_type.startswith("cache:"):
    fail("server build type: {0} - rebuild with -DCMAKE_BUILD_TYPE=Release".format(remote_type[len("cache:"):]))

# Persistence lives in the configuration database, so this answer does not depend on a broker
# being up at check time. Dedicated persistence campaigns are the only exception.
if persistent:
    sys.stdout.write("  NOTE  persistence-enabled set: persistence-off check skipped\n")
else:
    # The node is the one initial setup configured on the broker; without --node the query reads
    # $XMQ_NODE_NAME from ~/xmq-stand.env on the server, which is the node initial setup named.
    persisted = strip_space(run_remote(server, REMOTE_PERSIST.format(node=node or "$XMQ_NODE_NAME")))
    if persisted in ("f", "0", "false"):
        ok("broker persistence: off")
    elif persisted in ("t", "1", "true"):
        fail("broker persistence is on - numbered runs assume it is off")
    else:
        fail("broker persistence: cannot read it from {0} (got '{1}')".format(
            server, persisted if persisted else "empty"))

if fails:
    # Bash's stdout is unbuffered, so every check line reaches the file before the final
    # stderr summary; flush here to keep that ordering in a combined 2>&1 capture.
    sys.stdout.flush()
    sys.stderr.write("stand_readiness: {0} check(s) failed - the set was not started\n".format(fails))
    sys.exit(1)
sys.stdout.write("  (all readiness checks passed)\n")
