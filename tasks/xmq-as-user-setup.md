# Brief: run XMQ on the stand like a user setup, permanent persistence switch without bench profiles

## Context

On the home stand (thinker10 client, thinker11 broker) the non-XMQ brokers (FlashMQ, Mosquitto,
EMQX, HiveMQ) are ordinary systemd services with a fixed installed configuration. They have no
per-version bench directory and no `restart.sh`: `stand_run.py` finds the systemd unit, restarts it
with `systemctl restart`, and `LoadTest/broker_persistent_mode.py` switches persistence permanently
in the broker's configuration (for FlashMQ `storage_dir` in `/etc/flashmq/flashmq.conf`) and restarts
the active unit. The change lasts until the next switch.

XMQ is currently the exception:

- It runs from a per-version profile directory, currently `~/tmp/bench-<version>/` on thinker11
  (`xmq_server.conf`, `xmq_node.id`, `xmq_extensions.d`, `restart.sh`). Previously it was
  `~/bench-<version>/`; the working tree already has uncommitted edits moving those paths to
  `~/tmp/`.
- `LoadTest/stand_run.py` checks that profile, starts it through `restart.sh`, and treats XMQ
  differently from systemd-managed brokers.
- `LoadTest/stand_readiness.py` is given `--node bench-<version>` by `stand_run.py`.
- `xmq_runner/managed_run.cpp` has uncommitted changes from 2026-12-18 passing
  `--config "$HOME/tmp/<profile>/xmq_server.conf"` to the helper for `Bench` + `XMQ`.
- `LoadTest/broker_persistent_mode.py` has uncommitted changes learning about a standalone XMQ
  process and restarting it through `restart.sh` beside the config file.
- On thinker11 `/etc/systemd/system/xmq_server.service` still points to the removed
  `/home/alexeyp/bench-1.2.3` (`WorkingDirectory`/`ExecStart`), has malformed comment lines that
  systemd rejects as directives, and is `inactive`/`disabled`. A standalone broker from
  `~/tmp/bench-1.2.3/restart.sh` was started by hand instead.

The owner's goal: work with XMQ exactly like the other brokers — reproduce a user's setup, with no
special per-version profile or extra configuration beyond `initial_setup`. Persistence is switched
permanently in the node's stored settings (DB-backed node via the existing REST
`/PersistenceControl`, or the JSON `persistence` section for a file-backed config) and stays that way
until the next switch, exactly like FlashMQ's `storage_dir`. No new `xmq_server` command-line option
is needed or wanted.

Current stand facts:

- Home install prefix on thinker11 is `/home/alexeyp/.local`; the initial-setup config is
  `~/.local/etc/xmq/xmq_server.conf` with its own `xmq_node.id` (`ab891362-...`) and node row name
  `thinker11` in the shared PostgreSQL `xmq_node` table. The node row currently has
  `persist_enabled=1`, `persist_clean_start=1`, `persist_max_redis_connections=2`,
  `persist_max_queued_writes=1000`, `redis_uri=redis://theater:6379/0` (shared cluster Redis; the
  broker warns it is serving standalone under a namespace).
- The old bench profile node row `bench-1.2.3` has `persist_enabled=0` and
  `redis_uri=redis://localhost:6379`.
- `~/xmq-stand.env` on thinker11 holds the deployment values used by `./initial_setup thinker11`
  and by `~/.profile` (which exports `XMQ_ADMIN_PASSWORD` for login-shell helper calls).
- `LoadTest/broker_persistent_mode.py` already implements the permanent XMQ DB switch through
  `POST /PersistenceControl`: on `on` it sets `enabled=true`, `clean_start=true`,
  `max_redis_connections=2`, `max_queued_writes=1000`; on `off` it sets `enabled=false`; then it
  restarts the active systemd unit and waits for it. The benchmark values for `on` are the existing
  helper contract and stay as they are.

## What to build

1. **Remove XMQ profile-specific handling from `xmq_runner` and the persistence helper.**
   - `xmq_runner/managed_run.cpp`: remove the `Bench` + `xmq` branch that adds
     `--config "$HOME/tmp/<profile>/xmq_server.conf"` (and the now-unused profile escaping /
     `<cctype>` include if unused). The command is again the generic
     `python3 /usr/local/share/xmq/broker_persistent_mode.py <spec.broker> <on|off> [--force-restart]`
     over `ssh ... bash -lc`.
   - `LoadTest/broker_persistent_mode.py`: remove the standalone/profile fallback added for
     `~/tmp/bench-*` (`_xmq_process_running`, `_wait_for_port`, `_restart_xmq`,
     `_restart_xmq_if_running`, the standalone branches in `read_xmq`, `apply_xmq_database` and
     `--force-restart`, and `import socket` if no longer used). Restore systemd-unit semantics:
     XMQ is controlled through `systemctl` and the installed config; if no unit is active the
     helper fails with the existing clear message rather than looking for `restart.sh`. Keep the
     permanent `PersistenceControl` behavior and the read-back confirmation.

2. **Make `stand_run.py` treat XMQ like every other systemd broker.**
   - Remove the `broker.lower() != "xmq"` exemption in systemd-unit discovery so XMQ finds
     `xmq_server` (or an explicit `--systemd-unit`) the same way FlashMQ finds `flashmq`.
   - For XMQ with no `--systemd-unit`, use the discovered `xmq_server` unit and restart with
     `sudo -n systemctl restart xmq_server`; there is no bench profile, no `restart.sh`, no
     profile config/extension check, and no "systemd unit must be stopped" branch for XMQ.
   - Drop the `--node os.path.basename(bench_dir)` argument passed to `stand_readiness.py` for XMQ:
     let readiness use the remote node name from `~/xmq-stand.env` (`$XMQ_NODE_NAME`, i.e.
     `thinker11`) or read it explicitly without a bench-profile path.
   - Keep non-XMQ brokers working as they do today; do not break `--existing-broker` or
     `--systemd-unit` behavior. Remove obsolete profile-only code/comments where it belongs to XMQ
     rather than leaving dead branches.

3. **Stand setup on thinker11 (after the code change is verified locally).**
   - Restore `/etc/systemd/system/xmq_server.service` to launch the installed home binary with the
     initial-setup config, not a bench profile, e.g. `WorkingDirectory=/home/alexeyp` (or the
     config directory) and `ExecStart=/home/alexeyp/.local/bin/xmq_server -c
     /home/alexeyp/.local/etc/xmq/xmq_server.conf`, `User=alexeyp`, `Type=notify`,
     `Restart=always`, `WatchdogSec=30`, `LimitNOFILE=2097152`, `TimeoutStopSec=300`, with the
     broken comment lines fixed so systemd reports no "Failed to parse" warnings. The unit must be
     active and list the broker process as running from systemd.
   - If the node needs a clean state, run the documented one-time `./initial_setup thinker11` (or
     equivalent) so the node is a normal initial setup node, not a hand-edited benchmark profile.
   - Stop any standalone `xmq_server` process and remove `~/tmp/bench-1.2.3` only after the unit
     path and persistence switch are verified working; `~/tmp` is the approved scratch area on stand
     hosts, but the directory must no longer be required by any command.

4. **Update repository docs and scripts that still describe the XMQ profile exception.**
   - `LoadTest/STAND-RUNBOOK.md` and `AGENTS.md` in this repository: XMQ is a systemd service with
     the initial-setup config; no `~/tmp/bench-*`/`restart.sh` for XMQ; the systemd unit is not
     "must be stopped" for XMQ; keep the rest of the runbook accurate.
   - `LoadTest/agent_run.py`, `LoadTest/regression.py`, `gui-react/src/documentation/XmqRunnerDocumentation.jsx`
     and any other reference to XMQ bench profiles or `--bench-dir` in the reviewed files: update
     only what the new behavior makes wrong. The global `/home/alexeyp/.config/opencode/AGENTS.md`
     is owned by the user — do not edit it; report in the final summary if it still contains the
     old rule.
   - If website documentation is edited (`gui-react/src/documentation/*`), synchronize it to
     `~/workspace/xmq_web_site` and verify `node scripts/sync-documentation.js --check` there.

## What must not happen

- Do not commit or push in either repository; work stays in the working tree.
- Do not revert unrelated uncommitted edits already in the working tree (`AGENTS.md` prose,
  `STAND-RUNBOOK.md` `~/tmp` edits, `stand_run.py` `~/tmp` edits, `agent_run.py`,
  `regression.py`, `doc/persistence/StorageWriteRate.md`, `persistence/stand/README.md`,
  `tasks/qwen-port-bash-to-python-stage2.md`, `LoadTest/results/Bench/XMQ/1.2.3/Point-To-Point-50K-50K-50K-100K.txt`).
  Incorporate the profile workaround removal; do not reset the tree or use `git clean`.
- Do not add a new `xmq_server` CLI option, do not change the persistence switch values
  (`clean_start=true`, `max_redis_connections=2`, `max_queued_writes=1000` on `on`), listener
  ports, or the `*persistent*` scenario-name convention.
- Do not write to `Testing/`, `reports/`, other files in `tasks/`, or raw `LoadTest/results/`.
  Smoke logs go under `/tmp/opencode`.
- Do not leave the node's `persist_enabled` on after verification; leave it off and the unit active.
- Do not delete `~/tmp/bench-1.2.3` before the new systemd/initial-setup path is proven.

## Acceptance criteria

Each item names the command and the observable result; paste the command and its output. A check
that could not be run is reported as unverified with the reason, never as passed.

1. `cmake . && make -j8 xmq_runner` exits 0; paste the last build line and `git diff --stat`.
2. `python3 -m py_compile LoadTest/broker_persistent_mode.py LoadTest/stand_run.py LoadTest/stand_readiness.py`
   exits 0. Paste the command and exit status.
3. `git grep -n 'tmp/bench\|restart\.sh\|--config.*bench' -- xmq_runner LoadTest/broker_persistent_mode.py LoadTest/stand_run.py LoadTest/stand_readiness.py`
   prints no XMQ profile handling; paste the output (remaining unrelated matches must be explained).
4. Stand setup is real systemd: paste the output of
   `ssh thinker11 'systemctl is-active xmq_server; systemctl is-enabled xmq_server; pgrep -a -x xmq_server; systemctl show -p ExecStart -p WorkingDirectory xmq_server'`
   showing an active unit whose `ExecStart` uses the installed binary and the initial-setup config,
   not `/home/alexeyp/bench-1.2.3` or `/home/alexeyp/tmp/bench-1.2.3`.
5. Permanent persistence switch through the existing helper, pasted outputs:
   ```
   ssh thinker11 'bash -lc "python3 /usr/local/share/xmq/broker_persistent_mode.py XMQ --status"'
   ssh thinker11 'bash -lc "python3 /usr/local/share/xmq/broker_persistent_mode.py XMQ on --force-restart"'
   ssh thinker11 'bash -lc "python3 /usr/local/share/xmq/broker_persistent_mode.py XMQ --status"'
   ssh thinker11 'set -a; . ~/xmq-stand.env; set +a; psql "$XMQ_DATABASE_URI" -Atc "select name,persist_enabled,persist_clean_start,persist_max_redis_connections,persist_max_queued_writes from xmq_node where name='\''thinker11'\''"'
   ssh thinker11 'bash -lc "python3 /usr/local/share/xmq/broker_persistent_mode.py XMQ off --force-restart"'
   ssh thinker11 'bash -lc "python3 /usr/local/share/xmq/broker_persistent_mode.py XMQ --status"'
   ```
   `on` exits 0 and prints `on`, the row shows `1|1|2|1000`; `off` exits 0 and prints `off`, row
   shows `0`; `systemctl show -p MainPID xmq_server` (or `pgrep`) changes across the restarts.
   Paste all outputs and final `--status`.
6. `cd ~/workspace/xmq_public/LoadTest && ./stand_run.py --version 1.2.3 --dry-run` exits 0 and
   its output names the systemd unit `xmq_server` / `systemctl restart xmq_server`; paste the
   restart/setup lines and confirm no bench profile or `restart.sh` is named.
7. End-to-end without profiles, logs under `/tmp/opencode` only:
   - `stand_run.py` smoke:
     `./stand_run.py --version 1.2.3 --set Scenario-Set-Smoke.txt --out /tmp/opencode/xmq-as-user-smoke --results-dir /tmp/opencode/xmq-as-user-results --env Bench`
     exits 0; paste its final summary/record header.
   - `xmq_runner` managed smoke through a temporary short scenario/run file under `/tmp/opencode`
     (same shape as the earlier `Tiny` check, with `--managed-profile`, `--broker XMQ`,
     `--version 1.2.3`, `--out /tmp/opencode/...`) exits 0; paste `done: exit=0 record=...` and
     the `ssh ... broker_persistent_mode.py ...` line from `run.log`, proving there is no
     `--config .../bench-...` argument.
   - After both, paste `ssh thinker11 'systemctl is-active xmq_server; pgrep -a -x xmq_server'` and
     `ssh thinker11 'bash -lc "python3 /usr/local/share/xmq/broker_persistent_mode.py XMQ --status"'`
     showing unit active, no standalone process, persistence `off`.
8. Documentation check: paste `git diff --stat` for the files changed in this task and, if website
   documentation changed, the output of
   `cd ~/workspace/xmq_web_site && node scripts/sync-documentation.js --check` (exit 0). State
   explicitly whether `/home/alexeyp/.config/opencode/AGENTS.md` still has the old
   systemd-must-be-stopped / `~/tmp/bench-*` rule (it is not edited by this task).
9. State in one paragraph any choice made where this brief left room (exact systemd unit path/config
   if `~/.local/etc/xmq` vs `/etc/xmq`, whether old `~/tmp/bench-1.2.3` was removed) and any check
   that could not be run.
