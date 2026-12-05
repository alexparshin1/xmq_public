#!/usr/bin/env bash
# Kept for one release so .run.sh files written by an older xmq_runner, and any external caller,
# keep working: stand_run.py is the procedure, and this only execs it. The next release removes
# this file together with the declaration in packages/baseline/expected-removals.txt.
exec "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/stand_run.py" "$@"
