# Working notes for agents in this repository

## Communication

- Answer first, one or two sentences. Reasoning after, only if it changes the answer.
- No preamble ("Let me...", "I'll now..."), no closing summary of what you did, no
  restating the user's question.
- Progress updates: one line, only when work takes more than a couple of minutes.
- Show diffs, not whole files. Show command output only when quoting matters; otherwise
  the count or the one line that proves the point.
- If a request is ambiguous, ask one question instead of listing options.
- Long form only when the user asks for it: explanation, comparison, report, file.

## XMQ Initial Setup on a host

The procedure is `doc/InitialSetup.md`. The deployment values it needs - node
name and host, ports, Redis, database URI, and the `admin` and `cluster`
passwords - are not in the document: they are in `~/xmq-stand.env` on thinker10
and thinker11 (mode 600, not in version control). Load that file, do not invent
a password, and do not substitute defaults from the examples:

```bash
set -a; . "$HOME/xmq-stand.env"; set +a
```

On a shared accounts database the passwords must be the ones already stored
there; a chosen one is refused with `The admin password does not match the one
in the shared database`.

## Home load-test stand

The bench set runs with one command, from `LoadTest` on thinker10:

```bash
./stand_run.py --version <XMQ version>                            # full set, ~40 min; systemd unit xmq_server
./stand_run.py ... --managed-profile --set Scenario-Set-Smoke.txt   # ~2 min wiring check
```

Read `LoadTest/STAND-RUNBOOK.md` before running anything on the stand. Do not call
`LoadTest/run_scenario_set.py` or `run_load_test.py` directly: host, ports, restart command,
source addresses, record path and version string all belong to `stand_run.py`, and a hand-built
invocation has produced records that named a version that never ran. Do not invent flags for
`stand_run.py`; its `--help` is the list.
