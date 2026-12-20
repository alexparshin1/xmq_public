# Brief: `broker_persistent_mode.py` — one switch for broker persistence

## Context

The regression set runs in non-persistent mode; the persistent scenarios need each broker switched
into persistent mode first. The stand is thinker10 (client, this machine) and thinker11 (broker);
the brokers under test are XMQ, FlashMQ, Mosquitto, EMQX and HiveMQ.

Today the switching is four Bash scripts, and every one of them ssh-es from the client
(`--host HOST`) instead of running on the broker host:

- `LoadTest/set_persistence.sh` (XMQ) — installed in the package as
  `usr/local/share/xmq/set_persistence.sh` (listed in every `packages/baseline/*.json`), staged to
  AWS clients by `LoadTest/aws_campaign.sh:368`.
- `LoadTest/setup/brokers.conf/mosquitto/set_mosquitto_persistence.sh`,
  `.../emqx/set_emqx_persistence.sh`, `.../hivemq/set_hivemq_persistence.sh` — used as the sets'
  `--setup-cmd`; repo-only, **not** installed (`LoadTest/CMakeLists.txt` globs the LoadTest-root
  `*.sh` plus explicitly appended `.py` files, lines 9-57).
- FlashMQ: no script exists at all.

The replacement is one Python script, because the next step is Windows compatibility and Bash is
the obstacle. `xmq_runner` (C++) runs scenarios on the client and manages the broker over ssh; its
restart chain is at `xmq_runner/managed_run.cpp:434-444`
(`ssh -o BatchMode=yes <server> '~/<benchDir>/restart.sh'`). `RunSpec.broker`
(`xmq_runner/run_file.h:22`) holds the broker product name, default `XMQ`.
`run_scenario_set.py` runs `--setup-cmd` and then `--restart-cmd` before every scenario
(`run_scenario_set.py:892-910`).

## Agreed design (confirmed with the user 2026-12-16; do not relitigate)

1. **One** Python script, `LoadTest/broker_persistent_mode.py`, installed as part of the
   `xmq_server` package into `share/xmq`, running **locally on the broker host**. No ssh inside
   the script: `xmq_runner` and every caller wraps it in ssh.
2. The adapter registry is **Python, one file** — not JSON. Each adapter is a small record with
   the config path, the enable/disable operation, the storage wipe, the systemd unit(s) and the
   default port. Adding a broker is one block next to the others.
3. CLI:

   ```
   broker_persistent_mode.py <broker> <on|off> [--force-restart] [--config PATH]
                             [--service NAME] [--port N] [--status]
   ```

   `<broker>` is case-insensitive with aliases (`xmq`, `mosquitto`, `flashmq`, `hivemq`, `emqx`).
4. **Semantics** (the contract, exactly):
   - Read the broker's current persistence state. If it equals the requested one, do nothing and
     exit 0 — the script is idempotent, a repeated call never touches the broker.
   - If it differs and the broker **was running before the call**: stop → edit configuration →
     wipe storage → start → wait for the port → read the state back and confirm it applied.
   - If it differs and the broker was **not** running: edit + wipe only; never start it.
   - `--force-restart`: restart whenever the broker was running, even without a state change.
     Never starts a stopped broker, with or without the flag.
   - `--status` prints the current mode and exits 0 without changing anything.
5. All four Bash scripts are **replaced**, not kept beside the new one. Callers and package
   baselines are updated in the same task.
6. Python 3, standard library only. Edit XMQ's JSON with the `json` module — no `jq` (no jq on
   Windows). Service control sits behind `platform.system()`: systemd on Linux; the Windows branch
   may be a clear "not implemented on this platform" for now — the point is that the rest of the
   script (config editing, storage wipe) is portable.

## Per-broker knowledge (verified against the existing scripts and the manuals)

| Broker | Config | on | off | Storage wipe | Unit(s) | Default port |
|---|---|---|---|---|---|---|
| XMQ | `/etc/xmq/xmq_server.conf` | `persistence.enabled=true`, `clean_start=true`, `max_redis_connections=2`, `max_queued_writes=1000` | `enabled=false` (keep the rest) | — (Redis is external; the run measures from empty via `clean_start`) | `xmq_server` | 1883 |
| Mosquitto | `/etc/mosquitto/conf.d/zz-loadtest-persistence.conf` | write `persistence true` + `persistence_location /var/lib/mosquitto/` | delete the fragment | `/var/lib/mosquitto/mosquitto.db` | `mosquitto` | 1883 |
| EMQX | `/etc/emqx/emqx.conf`, between the markers `## Load-test durable sessions` / `## end durable sessions` | `durable_sessions { enable = true }` | `durable_sessions { enable = false }` | `<data_dir>/ds` **and** `<data_dir>/mnesia` (`data_dir` parsed from the conf, default `/var/lib/emqx`) | `emqx` | 1883 |
| HiveMQ | `/opt/hivemq-ce-*/conf/config.xml` | copy `config.file.xml` over it | copy `config.in-memory.xml` over it | `/opt/hivemq-ce-*/data/*`; then `chown hivemq:hivemq` the config | `hivemq` `hivemq-bench` | 1883 |
| FlashMQ | `/etc/flashmq/flashmq.conf` | ensure a `storage_dir <path>` line | remove the `storage_dir` line | the storage directory | `flashmq` | 1885 (the bench listener; `--port` overrides) |

Details that are easy to get wrong:

- **XMQ, two paths.** When the conf file carries the `persistence` section, edit it with `json`
  and restart. When it does not, the node keeps its settings in the shared database and the file
  is a bootstrap the broker rewrites: the only way in is the REST interface —
  `POST https://127.0.0.1:18883/Login` with `{"username":"admin","password":...}` (password from
  `XMQ_ADMIN_PASSWORD`, default user `admin`, as in `set_persistence.sh:19-20`), take `.token`,
  `POST /PersistenceControl` `{"action":"get"}`, modify `persistence`, send
  `{"action":"set","persistence":{...}}`, then restart and read back (`set_persistence.sh:96-126`).
  Without a password for a DB-stored node the script must fail with a message naming the variable.
- **EMQX wipe order trap.** Deleting `ds` while keeping `mnesia` makes EMQX wait for shard
  replicas that no longer exist and answer every persistent session "Server not available" —
  the failed AWS run of 2026-10-07 (`set_emqx_persistence.sh:5-8`). Both go, or neither.
- **Stop before wiping, everywhere.** A running broker rewrites its store: Mosquitto writes
  `mosquitto.db` at shutdown, EMQX holds mnesia open. The existing scripts all stop first; the
  Python adapters keep that order.
- **FlashMQ** has no persistence script today. `storage_dir` is the whole switch: flashmq.conf(5)
  says "Not specifying this will turn off persistence". On = add/keep the line, wipe the dir;
  off = remove the line, wipe the dir.

## What to build

1. **`LoadTest/broker_persistent_mode.py`** — the registry and the contract loop above. Errors
   name the object and the reason on one line (house error-message style). Exit codes: 0 success,
   2 usage/unknown broker, 1 runtime failure (broker never came back, config not editable).
2. **`xmq_runner/managed_run.cpp`** — in the per-scenario loop, before the restart step at
   `:434`, run over ssh: scenario file name contains `persistent` →
   `ssh -o BatchMode=yes <server> 'python3 /usr/local/share/xmq/broker_persistent_mode.py
   <spec.broker> on'`, otherwise the same with `off`. The existing restart chain stays as it is;
   a double restart when the state changes is accepted — the script is idempotent and the chain
   is what every scenario already goes through. `spec.broker` is the product name already in
   `RunSpec` (`run_file.h:22`). If the ssh call fails (stand unreachable, script missing, broker
   never came back), the scenario aborts with that failure — an unreachable broker host is
   invalid test conditions, not a state to run in; never skip the persistence switch and continue.
3. **Packaging.**
   - `LoadTest/CMakeLists.txt`: append the script explicitly, the pattern of lines 17-51
     (`LIST(APPEND XMQ_SCN_FILES ...)`); it is installed by the existing `IF (NOT WIN32)` block.
     A Windows install of a Unix tool is a separate decision — do not make one.
   - Delete the four Bash scripts (`set_persistence.sh` and the three `set_*_persistence.sh`).
   - Every `packages/baseline/*.json`: drop the
     `usr/local/share/xmq/set_persistence.sh` line, add
     `usr/local/share/xmq/broker_persistent_mode.py` (keep the file's sort order).
   - `packages/baseline/expected-removals.txt`: add
     `usr/local/share/xmq/set_persistence.sh` (one line, no leading slash — the file's header
     explains the format).
4. **Callers.**
   - `LoadTest/aws_campaign.sh:368`: stage the `.py` instead of `set_persistence.sh` (the
     `chmod +x *.py` line right after already covers it).
   - `LoadTest/Scenario-Set-AWS-Persistence.txt`: the header comment names `set_persistence.sh`;
     update it to the new script.
   - `LoadTest/README.md` (~lines 138-141): the persistence paragraph names the old mechanism;
     update the names.
   - Do **not** restructure `run_scenario_set.py`: its `--setup-cmd`/`--restart-cmd` contract
     stays; sets that switch persistence now call the new script through ssh inside their
     `--setup-cmd`.

## What must not happen

- No commit, no push. Work stays in the working tree.
- Do not touch `Testing/`, `tasks/` (this brief excepted) or `reports/`.
- Do not touch anything under `LoadTest/results/` — raw run logs live there and are not in git.
- Do not change the bench-profile values (`max_redis_connections=2`, `max_queued_writes=1000`),
  the default ports, or the `*persistent*` scenario-name convention.
- Do not add dependencies beyond the Python standard library; do not reintroduce `jq`, `bash -c`
  or `os.system` anywhere in the new script.

## Acceptance criteria

Each item names the command and the observable result; paste the command and its output. A check
that could not be run is reported as unverified with the reason, never as passed.

1. `python3 LoadTest/broker_persistent_mode.py --help` exits 0 and prints the usage line with
   `<broker> <on|off>`, `--force-restart` and `--status`; paste the output.
2. `python3 LoadTest/broker_persistent_mode.py NoSuchBroker on` exits 2 and prints a message
   naming the known brokers; paste the output.
3. `python3 -m py_compile LoadTest/broker_persistent_mode.py` exits 0.
4. Portability guards: `grep -n "jq\|os\.system\|bash -c" LoadTest/broker_persistent_mode.py`
   prints nothing, and `grep -n "platform.system" LoadTest/broker_persistent_mode.py` prints the
   service-control branch; paste both outputs.
5. The stopped-broker path (the only one testable without a live broker), FlashMQ against a
   fixture — paste every command and its output:
   ```
   printf 'listen {\n  protocol mqtt\n  port 1885\n}\n' > /tmp/fmq.conf
   python3 LoadTest/broker_persistent_mode.py FlashMQ on \
       --config /tmp/fmq.conf --service fmq-no-such-unit --port 1
   grep storage_dir /tmp/fmq.conf          # the line is present
   python3 LoadTest/broker_persistent_mode.py FlashMQ on \
       --config /tmp/fmq.conf --service fmq-no-such-unit --port 1   # second call: no-op, exit 0
   python3 LoadTest/broker_persistent_mode.py FlashMQ off \
       --config /tmp/fmq.conf --service fmq-no-such-unit --port 1
   grep -c storage_dir /tmp/fmq.conf       # prints 0
   ```
6. The XMQ JSON edit against a fixture — paste the commands and outputs:
   ```
   printf '{"persistence": {"enabled": false}}' > /tmp/xmq.conf
   python3 LoadTest/broker_persistent_mode.py XMQ on --config /tmp/xmq.conf \
       --service xmq-no-such-unit --port 1
   python3 -c "import json; d=json.load(open('/tmp/xmq.conf')); \
   print(d['persistence']['enabled'], d['persistence']['clean_start'])"   # True True
   ```
7. The old scripts are gone and nothing tracked still references them: `git grep -n
   "set_persistence\|set_mosquitto_persistence\|set_emqx_persistence\|set_hivemq_persistence"`
   prints only lines in this brief and in `CHANGELOG.md` history entries; paste the output.
8. Packaging diffs: `git diff packages/baseline/` shows `set_persistence.sh` dropped from every
   baseline JSON, `broker_persistent_mode.py` added, and the line present in
   `expected-removals.txt`; `git diff LoadTest/CMakeLists.txt` shows the script appended; paste
   the diffs (`git diff --stat` for the baselines is enough for the ten JSON files).
9. `xmq_runner` builds: from the repository root, `cmake . && make -j8 xmq_runner` exits 0;
   `git diff xmq_runner/managed_run.cpp` shows only the persistence hook before the restart
   step; paste the last build line and the diff.
10. Stand smoke test on thinker11 — a failure here aborts the check, it is never reported as
    passed or skipped:
    ```
    ssh -o BatchMode=yes -o ConnectTimeout=10 thinker11 true
    ```
    If this exits non-zero, paste its output and stop: the stand is unreachable, the conditions
    are invalid, and the criterion fails with that reason. Never substitute a local run for it.
    Only when the ssh check passes, continue:
    ```
    ssh thinker11 'python3 /usr/local/share/xmq/broker_persistent_mode.py XMQ --status'
    ssh thinker11 'sudo -n systemctl is-active xmq_server'
    ```
    The first prints the current mode; if it says off and the second says active, then
    `ssh thinker11 'python3 /usr/local/share/xmq/broker_persistent_mode.py XMQ on'` restarts the
    broker, the port wait passes, and a second identical call is a no-op. Paste all outputs.
    Any non-zero exit or an unexpected message is a failed criterion, pasted as-is.