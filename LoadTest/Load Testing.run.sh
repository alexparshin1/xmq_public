#!/usr/bin/env python3
# XMQ stand run file, shipped with xmq_runner. It is a script, not a config format: the
# scenarios are listed below, and everything about the broker and the client network - server,
# credentials, NIC, source addresses - comes from
# ~/.config/xmq/xmq_runner/xmq_scn.settings (xmq_runner F6 Settings). XMQ_ENV selects the
# environment and therefore ~/xmq_runner/<XMQ_ENV>/results (Bench when unset).
#
#   ./"Load Testing.run.sh"                         run it in a window (or under screen)
#   ./"Load Testing.run.sh" --broker X --version Y  the same, naming the broker
#   xmq_runner --run <this file>                    watch it, and start or stop it
#
# The broker and its version are not in this file: xmq_runner asks for them when the run starts,
# and a hand run passes them as the two arguments above.
# The exit status of this file is the exit status of the run.
import os
import shutil
import subprocess
import sys

# Scenarios to run, in order: the names stand_run.py resolves in the user directory and then next
# to its own script. Edit this list to change the set; xmq_runner --edit shows the same choices
# as a checklist.
scenarios = [
    "Fan-In-50K-500-50K-50K",
    "Point-To-Point-50K-50K-50K-100K",
    "500K-Connections-5000-rate",
    "Point-To-Point-TLS-50K-50K-50K-100K",
    "Fan-Out-5-1000-5-250K-5min",
    "500K-Subscriptions-5000-rate",
]

def stand_run_script():
    here = os.path.dirname(os.path.abspath(__file__))
    candidates = [os.environ.get('XMQ_RUNNER_PACKAGE_DIR', ''), here,
                  os.path.join(here, '..', 'share', 'xmq', 'xmq_runner'),
                  os.path.join(here, '..', 'share', 'xmq')]
    for directory in candidates:
        if directory:
            path = os.path.join(directory, 'stand_run.py')
            if os.path.isfile(path):
                return path
    runner = shutil.which('xmq_runner')
    if runner:
        prefix = os.path.dirname(os.path.dirname(os.path.realpath(runner)))
        for sub in ('share/xmq/xmq_runner', 'share/xmq', 'etc/xmq_runner', 'lib/xmq'):
            path = os.path.join(prefix, sub, 'stand_run.py')
            if os.path.isfile(path):
                return path
    return os.path.join(here, 'stand_run.py')

script = stand_run_script()
arguments = [
    "stand_run.py",
    "--existing-broker",
    "--set", "|".join(scenarios),
] + sys.argv[1:]
if sys.platform.startswith('win'):
    # os.execv cannot start a .py file directly on Windows and loses redirected handles there;
    # run it through this interpreter as a child and propagate its exit status.
    sys.exit(subprocess.call([sys.executable, script] + arguments[1:]))
else:
    os.execv(script, arguments)
