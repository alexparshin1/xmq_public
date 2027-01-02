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

import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

try:
    import fcntl
except ImportError:
    fcntl = None

if os.name == "nt":
    import msvcrt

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
  --log FILE             Log file for the run (default: ~/xmq_runner/results/raw/<XMQ_ENV>/agent-<date-time>.log).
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
    # pgrep exists on Linux and FreeBSD; /proc is not guaranteed to be mounted on FreeBSD.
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


def acquire_lock_windows(path, blocking, timeout=15.0):
    """Open and lock byte 0 of path with msvcrt; return the open file or None."""
    lock_file = open(path, "a+b")
    try:
        lock_file.seek(0, os.SEEK_END)
        if lock_file.tell() == 0:
            lock_file.write(b"0")
            lock_file.flush()
        deadline = time.monotonic() + timeout
        while True:
            lock_file.seek(0)
            try:
                msvcrt.locking(lock_file.fileno(), msvcrt.LK_NBLCK, 1)
                return lock_file
            except OSError:
                if not blocking or time.monotonic() >= deadline:
                    lock_file.close()
                    return None
                time.sleep(0.02)
    except Exception:
        lock_file.close()
        raise


def run_detached_child(log, status_file, runner, forward):
    """The detached half: run the set, then record its exit code and duration."""
    child_lock = None
    if os.name == "nt":
        lock_path = os.environ.get("XMQ_AGENT_LOCK_PATH", "")
        if lock_path:
            try:
                with open(os.environ["XMQ_AGENT_LOCK_STARTED"], "w") as marker:
                    marker.write("started\n")
            except (KeyError, OSError):
                pass
            child_lock = acquire_lock_windows(lock_path, blocking=True, timeout=15.0)
            if child_lock is None:
                with open(status_file, "w") as status:
                    status.write("exit=1 finished={0} (another run holds {1})\n".format(
                        time.strftime("%Y-%m-%d %H:%M:%S"), lock_path))
                return 1
            try:
                with open(os.environ["XMQ_AGENT_LOCK_LOCKED"], "w") as marker:
                    marker.write("locked\n")
            except (KeyError, OSError):
                pass
    started = time.monotonic()
    with open(log, "wb") as output:
        code = subprocess.call([sys.executable, runner] + forward, stdout=output,
                               stderr=subprocess.STDOUT)
    elapsed = int(time.monotonic() - started)
    with open(status_file, "w") as status:
        status.write("exit={0} elapsed={1}s finished={2}\n".format(
            code, elapsed, time.strftime("%Y-%m-%d %H:%M:%S")))
    if child_lock is not None:
        child_lock.close()
    return code


def main():
    # The run log is a file: line-buffer, or the agent sees the set's progress late and in bursts.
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
    lock = os.path.join(os.environ.get("TMPDIR") or tempfile.gettempdir(), "xmq-stand-run.lock")
    try:
        if os.name == "nt":
            lock_file = acquire_lock_windows(lock, blocking=False)
            if lock_file is None:
                sys.stderr.write("agent_run: another run holds {0} - wait for it, or read its log\n".format(lock))
                return 1
        else:
            lock_file = open(lock, "a+b")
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
    results_root = scenario_settings.raw_dir()
    if not log:
        log = os.path.join(results_root,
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
    detach = {}
    marker_dir = ""
    child_env = None
    if os.name == "nt":
        flags = 0
        for name in ("CREATE_NEW_PROCESS_GROUP", "DETACHED_PROCESS"):
            flags |= getattr(subprocess, name, 0)
        # An OpenSSH session on Windows owns its process tree in a job object; a detached child
        # without breakaway is terminated as soon as the SSH command (or its cmd.exe) exits.
        flags |= 0x01000000  # CREATE_BREAKAWAY_FROM_JOB
        detach["creationflags"] = flags
        marker_dir = tempfile.mkdtemp(prefix="xmq-agent-lock-")
        child_env = dict(os.environ)
        child_env["XMQ_AGENT_LOCK_PATH"] = lock
        child_env["XMQ_AGENT_LOCK_STARTED"] = os.path.join(marker_dir, "started")
        child_env["XMQ_AGENT_LOCK_LOCKED"] = os.path.join(marker_dir, "locked")
    else:
        detach["start_new_session"] = True
        detach["pass_fds"] = (lock_file.fileno(),)
    child = [sys.executable, os.path.abspath(__file__), "--__detached-child",
             log, status_file, runner] + forward
    try:
        process = subprocess.Popen(child, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                   stderr=subprocess.DEVNULL, env=child_env, **detach)
    except OSError:
        # A job object that forbids breakaway refuses the flag; retry without it (interactive
        # shells are not in such a job, and the child survives there either way).
        if os.name == "nt" and detach.get("creationflags", 0) & 0x01000000:
            detach["creationflags"] &= ~0x01000000
            try:
                process = subprocess.Popen(child, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                           stderr=subprocess.DEVNULL, env=child_env, **detach)
            except OSError:
                shutil.rmtree(marker_dir, ignore_errors=True)
                lock_file.close()
                raise
        else:
            shutil.rmtree(marker_dir, ignore_errors=True)
            lock_file.close()
            raise
    if os.name == "nt":
        started_marker = child_env["XMQ_AGENT_LOCK_STARTED"]
        locked_marker = child_env["XMQ_AGENT_LOCK_LOCKED"]
        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline and not os.path.exists(started_marker):
            time.sleep(0.01)
        # The child cannot take the lock while this process holds it; hand it over once the child
        # is running, then wait until the child owns it before returning to the caller.
        lock_file.close()
        while time.monotonic() < deadline and not os.path.exists(locked_marker):
            time.sleep(0.01)
        shutil.rmtree(marker_dir, ignore_errors=True)

    print("started: pid {0} (stand_run.py detached)".format(process.pid))
    print("log:     {0}".format(log))
    print("status:  {0}   (exit code and duration appear here when the set ends)".format(status_file))

    # The record path stand_run.py will use: ~/xmq_runner/results/raw/<XMQ_ENV>/<broker>/<version>/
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
        re.sub(r"[^A-Za-z0-9.\-]", "-", forwarded_value("--broker", "XMQ")),
        version or "<version>",
        "stand_run",
        time.strftime("%y-%m-%d-%H-%M" if os.name == "nt" else "%y-%m-%d-%H:%M"))
    print("record:  {0}".format(os.path.join(record_dir, "record.txt")))
    print()
    print("stop reading here: end the turn. The client must stay idle while the set runs.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
