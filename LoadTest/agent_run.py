#!/usr/bin/env python3
# Start a bench run from an agent session and return immediately.
#
#   ./agent_run.py --version 1.1.2 --managed-profile --file   # restarts the broker's systemd unit per scenario
#
# Why this exists: an agent on this host runs its model on this host, and this host is the load
# client. While the agent is generating tokens, the client is busy - and a set that takes forty
# minutes cannot be held inside one tool call anyway. So the run is started detached, its output
# goes to a log file, and the agent's turn ends. The agent then reads the log and the record when
# it is asked again, instead of pretending an answer it never saw.
#
# Everything after this script's own options goes to stand_run.py unchanged, so the two cannot
# disagree about what a run is. stand_run.py is still the thing that writes the record: this only
# starts it in the background and tells you where to look.

import fcntl
import os
import re
import subprocess
import sys
import time

import scenario_settings


SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))


def usage(stream=None):
    if stream is None:
        stream = sys.stdout
    text = """Usage: {script} [own options] [stand_run.py options]

  Starts stand_run.py detached, prints where its output and status are, and exits at once.
  The agent must end its turn here: every token it generates afterwards is CPU taken from the
  load client while the run is measuring.

Own options:
  --wait                 Run in the foreground instead of detaching. Only for a person watching;
                         an agent that does this holds a tool call open for the whole set.
  --log FILE             Log file for the run (default: ~/xmq_runner/<XMQ_ENV>/results/raw/agent-<date-time>.log).
  --skip-readiness       Skip stand_readiness.py (persistence off, Release builds). Use only for
                         an intentionally different configuration, never for a published set.
  -h, --help             This.

Everything else - --version, --managed-profile, --systemd-unit, --set, --file, --dry-run - is
passed to stand_run.py. --version is still required; read ./stand_run.py --help for the rest.

Exit status: 0 once the run is started (or once a --wait run finished with its status), non-zero
if it cannot be started at all. The run's own exit status is written to <log>.status and, when
the run ends, printed there.
""".format(script=os.path.basename(sys.argv[0]))
    stream.write(text)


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


def run_detached_child(log, status_file, runner, forward):
    """The detached half: run the set, then record its exit code and duration."""
    started = time.monotonic()
    with open(log, "wb") as output:
        code = subprocess.call([sys.executable, runner] + forward, stdout=output,
                               stderr=subprocess.STDOUT)
    elapsed = int(time.monotonic() - started)
    with open(status_file, "w") as status:
        status.write("exit={0} elapsed={1}s finished={2}\n".format(
            code, elapsed, time.strftime("%Y-%m-%d %H:%M:%S")))
    return code


def main():
    # The run log is a file: line-buffer, or the agent sees the set's progress late and in bursts.
    try:
        sys.stdout.reconfigure(line_buffering=True)
    except (AttributeError, ValueError):
        pass
    log = ""
    wait_mode = 0
    skip_readiness = 0
    forward = []

    argv = sys.argv[1:]
    # Internal invocation used to detach the foreground run without a shell.
    if argv[:1] == ["--__detached-child"]:
        return run_detached_child(argv[1], argv[2], argv[3], argv[4:])

    i = 0
    while i < len(argv):
        arg = argv[i]
        if arg == "--wait":
            wait_mode = 1
        elif arg == "--log":
            if i + 1 >= len(argv):
                sys.stderr.write("agent_run: --log needs a file\n")
                return 1
            log = argv[i + 1]
            i += 1
        elif arg == "--skip-readiness":
            skip_readiness = 1
        elif arg in ("-h", "--help"):
            usage()
            return 0
        else:
            forward.append(arg)
        i += 1

    if xmq_scn_running():
        sys.stderr.write("agent_run: xmq_scn is already running - another load test is in progress\n")
        return 1

    # A lock rather than a pattern match: pgrep -f would match any shell whose command line mentions
    # stand_run.py, including the one that called this script. It lives outside the repository so a
    # second checkout cannot start a second set against the same server.
    lock = os.path.join(os.environ.get("TMPDIR") or "/tmp", "xmq-stand-run.lock")
    try:
        lock_file = open(lock, "w")
    except OSError:
        sys.stderr.write("agent_run: cannot open " + lock + "\n")
        return 1
    try:
        fcntl.flock(lock_file, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        sys.stderr.write("agent_run: another run holds {0} - wait for it, or read its log\n".format(lock))
        return 1

    # The record path is decided by stand_run.py from --version, so name the log the same way and
    # print both: the agent should be able to say where the result will be before there is one.
    version = ""
    for index, arg in enumerate(forward):
        if arg == "--version" and index + 1 < len(forward):
            version = forward[index + 1]
        elif arg.startswith("--version="):
            version = arg[len("--version="):]

    # stand_run.py runs the readiness checks itself; only forward the override, so every entry path
    # (direct stand_run.py, agent_run.py, regression.py) checks exactly once.
    if skip_readiness:
        forward.append("--skip-readiness")

    stamp = time.strftime("%Y-%m-%d-%H%M")
    results_root = scenario_settings.results_dir()
    if not log:
        log = os.path.join(results_root, "raw",
                           "agent-{0}-xmq{1}.log".format(stamp, version or "unknown"))
    log_dir = os.path.dirname(log)
    if log_dir:
        try:
            os.makedirs(log_dir, exist_ok=True)
        except OSError:
            sys.stderr.write("agent_run: cannot create " + log_dir + "\n")
            return 1
    status_file = log + ".status"
    runner = os.path.join(SCRIPT_DIR, "stand_run.py")

    if wait_mode:
        with open(log, "wb") as output:
            process = subprocess.Popen([sys.executable, runner] + forward, stdout=subprocess.PIPE,
                                       stderr=subprocess.STDOUT)
            for chunk in iter(process.stdout.readline, b""):
                sys.stdout.buffer.write(chunk)
                sys.stdout.buffer.flush()
                output.write(chunk)
            process.wait()
        code = process.returncode
        with open(status_file, "w") as status:
            status.write("exit={0} finished={1}\n".format(code, time.strftime("%Y-%m-%d %H:%M:%S")))
        return code

    with open(status_file, "w"):
        pass
    process = subprocess.Popen([sys.executable, os.path.abspath(__file__), "--__detached-child",
                                log, status_file, runner] + forward,
                               stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL, start_new_session=True,
                               pass_fds=(lock_file.fileno(),))

    print("started: pid {0} (stand_run.py detached)".format(process.pid))
    print("log:     {0}".format(log))
    print("status:  {0}   (exit code and duration appear here when the set ends)".format(status_file))

    # The record path stand_run.py will use: ~/xmq_runner/<XMQ_ENV>/results/raw/<broker>/<version>/
    # stand_run/<stamp>. Derived here only to be printed before the run exists; stand_run.py decides
    # the real one and prints it in the log as "record     :", which is the line to trust.
    def forwarded_value(name, default):
        for index, arg in enumerate(forward):
            if arg == name and index + 1 < len(forward):
                return forward[index + 1]
            if arg.startswith(name + "="):
                return arg[len(name) + 1:]
        return default

    record_dir = os.path.join(
        results_root,
        "raw",
        re.sub(r"[^A-Za-z0-9.\-]", "-", forwarded_value("--broker", "XMQ")),
        version or "<version>",
        "stand_run",
        time.strftime("%y-%m-%d-%H:%M"))
    print("record:  {0}".format(os.path.join(record_dir, "record.txt")))
    print()
    print("stop reading here: end the turn. The client must stay idle while the set runs.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
