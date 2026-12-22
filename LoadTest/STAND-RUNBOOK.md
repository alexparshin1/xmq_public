# Home stand: one bench run

Internal runbook for running the bench set on the home stand. Not product documentation and not
mirrored to the website: it names our hosts, our accounts and our paths.

## The stand

- **thinker10** - client and load generator. Runs everything below. 29 source addresses
  `10.1.1.150`-`178` on the client port - **the interface that already has an address and a link**
  (`LOWER_UP`), e.g. `enp87s0` when the cable is in that port. Never bind them to a port in
  `NO-CARRIER`: that creates a metric-0 `10.1.1.0/24 dev <iface>` route which wins over the working
  port's metric-100 route, so ssh and pings to the stand go into the dead port while the internet
  still works through the default route. Pass that interface as `--iface` to `make_ip_addresses.py`
  and as `--nic` to `stand_run.py`.
- **thinker11** - broker under test, run as the installed systemd service (`xmq_server` for XMQ,
  `flashmq` for FlashMQ, and so on) from its normal configuration. There is no per-version bench
  profile or `restart.sh`.
- **theater** - cluster tests only, not part of this set.

Only one broker may own port 1883. `stand_run.py --managed-profile` restarts the unit under test
through `systemctl` before each scenario and stops the other broker units it finds active;
`--keep-other-brokers` turns that into a refusal instead.

## The broker must be configured

A broker that has no configuration listens on 1883 and refuses every client with
`Authentication failed`, so the set dies on its first scenario. Take a node from reset or from a
half-finished attempt to a finished setup in one command:

```bash
./initial_setup thinker11
```

It stops the broker, checks that 1883, 8883 and the web port are free, moves the local account
file aside, starts `xmq_server --reset-configuration` detached, signs in as the passwordless
`admin`, submits `/InitialSetupControl` with the values in `~/xmq-stand.env` on thinker11, and
then verifies the result: the echo matches the request, the new administrator password works,
`setup_required` is false, the three ports listen, and the log names the Redis server and the
user database. Exit status 0 means every one of those passed.

The values are never on the command line: the request body is built by `jq` from the environment
and written to a mode-600 temporary file, so no password appears in `ps`.

`--dry-run` prints the request with the passwords masked and changes nothing. `--no-reset`
submits against a broker already sitting in the pre-setup state. There is no separate reset
script: `initial_setup --reset-only` stops after the reset, and that node has no accounts, no
Redis and no user database, so every login is refused until Initial Setup runs.

## The XMQ broker service

XMQ runs the way a user installs it: build and install the version under test on thinker11 in
`~/workspace/xmq` (`cmake . && make -j8 install`), run `./initial_setup thinker11` once, and let
the systemd unit `xmq_server` run the installed binary with that configuration, for example
`/home/alexeyp/.local/bin/xmq_server -c /home/alexeyp/.local/etc/xmq/xmq_server.conf`. There is no
per-version bench directory and no `restart.sh`.

The unit is kept active (`systemctl is-active xmq_server`). A managed run restarts it through
`systemctl restart xmq_server`, and switching persistence through
`LoadTest/broker_persistent_mode.py` changes the node's stored setting permanently through the
broker's control API and restarts the same unit; the setting lasts until the next switch.

XMQ's storage URI can be selected in the same switch:

```bash
python3 broker_persistent_mode.py XMQ --backend-uri redis://user:password@redis_server:6379/2
python3 broker_persistent_mode.py XMQ --backend-uri none
```

`none` is another spelling of `off`. `redis://` is written to `persistence.redis_uri`; a build
that answers with `persistence.uri` gets the generic key instead. `postgresql://`, `mysql://` and
`sqlite3://` are accepted for the 1.2.4 backends and are refused with a named reason by a broker
that has no `persistence.uri` yet. The mode argument stays available: `--backend-uri` alone
enables persistence, `durable` remains Redis-only.

## The one command

From `~/workspace/xmq_public/LoadTest` on thinker10:

```bash
./stand_run.py --version 1.1.2
```

`--version` is the XMQ version the run measures, and it is the one input that changes between
runs: it goes into the record header, and it names both the log directory under `results/raw/` and
the results directory `--file` files under. The broker itself is the installed systemd service on
thinker11. Every run gets a directory of its own, named by the environment, the broker, the
version and the start time:

```
results/raw/<Bench|AWS>/<broker>/<version>/<run file or stand_run>/<YY-MM-DD-HH:MM>/
```

A run started from `xmq_runner` is named by its run file; one started by hand here answers
`stand_run`. `record.txt`, `run.log` and the per-scenario logs all sit in that directory, so the
path on the screen is the path the logs are in. `--env` says which environment the run belongs to:
it names that first component and it is what `--file` files the record under, because home-stand
and AWS numbers are different instruments and must never be filed as one series. The broker
account defaults to `user` with password `Secret#123`; both are overridden with `--user` and
`--password`. Everything else - systemd unit discovery, restart command, wait for 1883, CPU/RSS
sampling, client NIC, source subnet and address range, record path - is fixed in the script.

Add `--file` to file the record into `LoadTest/results/Bench/<version>/` after a successful run.
Filing replaces a version's directory, so compare against the previous version's numbers first.

Check the plan without starting anything:

```bash
./stand_run.py --version 1.1.2 --managed-profile --dry-run
```

Prove the wiring in about two minutes, before committing forty:

```bash
./stand_run.py --version 1.1.2 --managed-profile --set Scenario-Set-Smoke.txt
```

That set is one short scenario and exists only to show that restart, readiness wait, stats
sampling and record writing all work against the systemd service. Its numbers are not a
measurement: never file or publish them.

`--set` also accepts a list of scenario names instead of a set file: names without extensions,
separated by `|`, each resolved to `<name>.scn` next to the script:

```bash
./stand_run.py --version 1.1.2 --set 'Fan-Out-5-1000-5-250K-5min|500K-Connections-5000-rate'
```

A published set stays a `Scenario-Set-*.txt` file - that is what `regression.py`,
`stand_readiness.py` and the documentation name - and the list form is for ad-hoc runs.

The full set takes about 40 minutes. Scenario by scenario it prints `restarting the broker`,
`running`, then `p50 Nus over M samples`. The end looks like:

```
== result (40m10s) ==
Summary - interval p50, as xmq_scn reports them:

  Scenario                              p50      Samples
  ──────────────────────────────────────────────────────
  Fan-Out-5-1000-5-250K-5min             2256us        11
  ...
  record: .../results/raw/Bench/XMQ/1.1.2/stand_run/26-11-16-18:00/record.txt
```

## Running a set from an agent session

A forty-minute set cannot be held inside one tool call, and this host runs the model that would
be holding it. `agent_run.py` starts the same `stand_run.py` detached and returns at once:

```bash
./agent_run.py --version 1.1.2 --file
```

It prints the log, a `.status` file that receives the exit code and duration when the set ends,
and the record path it expects. Everything else is passed to `stand_run.py` unchanged, so the
record is still written by the script that owns it; this only decides when it runs.

The point is the turn ends there. `stand_run.py` is not modified, and nothing stops an agent from
generating tokens during a set - that is what the run would then measure, so the log and the
record should be read afterwards, not watched.

## Writing a run, then watching it

`xmq_runner` is Linux, and that is a decision rather than a gap: it drives bash scripts that
restart a broker over ssh, and a second implementation of "what a run is" would be a second answer
to the question the record depends on. A Windows port is not part of this version; a Windows
machine reaches the stand through WSL or ssh.

The load client itself is the same `xmq_scn` on every platform. What a WSL2 client cannot give is
the network: it reaches the broker through a virtual adapter and NAT, so its figures belong to
that path and not to the broker, and a measurement is taken from a host running Linux rather than
from a virtual one.

A bench run needs a broker, its version, a set, a host and a handful of switches. The run file keeps
what belongs to the measurement - the set, the host, the interface range, the switches - and the
broker and its version are asked in the setup dialog when the run starts. Getting one of them wrong
is only visible after forty minutes, which is why they are asked every time and are never prefilled
from the file. `xmq_runner --edit` is a form over the rest: it writes a run file, and nothing else.

```bash
cmake .                                  # from the repository root
cmake --build . --target xmq_runner
cmake --install . --component runner
xmq_runner --edit                        # create a run file
xmq_runner --edit xmq-1.1.2.run.py
```

The default home install puts the binary in `~/.local/bin` and its scenario sets,
.scn scenario files and helper scripts in `~/.local/etc/xmq_runner`.
Run files live in `~/.local/var/lib/xmq/xmq_runner/` for the default home install, or
`/var/lib/xmq/xmq_runner/` for a system install. Raw logs and filed benchmarks
live in its `results/raw/` and `results/Bench/` subdirectories. On a system install,
the administrator must make the state directory writable by the account running benchmarks.
Existing results and run files are not migrated automatically.

Enter edits a value, Enter again keeps it, arrows move, F2 writes the file, Esc leaves without
writing. The Scenarios field is a checklist of the `*.scn` scenarios next to `stand_run.py`:
`Tab`/`Shift-Tab` move between fields, `↑`/`↓` move inside the list (Home/End and PageUp/PageDown
jump), and Space or Enter toggles a scenario. The chosen names become the `scenarios = [...]` array
at the top of the run file. A value that cannot work - a scenario that is not there, a host that is
empty - is refused with the reason, and the form stays open.

The file it writes is a Python script, not a private format: the invocation `stand_run.py` would
get from a person, one flag per line and each value its own list element, so nothing needs shell
quoting. It names no broker and no version, so one file measures whatever it is pointed at; its
name is the time it was written. It runs as it stands, with the broker passed as arguments - they
reach `stand_run.py` after the file's own flags, so they win:

```bash
../runs/2026-11-18-1729.run.py --broker FlashMQ --version 1.27.4
../runs/2026-11-18-1729.run.py --broker FlashMQ --version 1.27.4 --dry-run
```

Run files written before 1.2.1 keep the old `.run.sh` name and are shell scripts that exec
`stand_run.sh`; the loader accepts both extensions and runs such a file as it is. `stand_run.sh`
itself remains for this release as a one-line wrapper around `stand_run.py`, so a saved file or an
external caller naming it still works.

### The screen a run passes through

Starting from the run-file list, or from the run screen, opens a screen first:

```
┌[■]───────────────────────── Run setup ─────────────────────────┐
│                                                                │
│ Broker                                                         │
│  FlashMQ                                                       │
│ Version                                                        │
│  1.27.4                                                        │
│ Interface                                                      │
│  < enp87s0 >                                                   │
│ First address                                                  │
│  10.1.1.150                                                    │
│ Addresses                                                      │
│  29  (29 present)                                              │
│ Restart broker                                                 │
│  < no >                                                        │
│                                                                │
│                      Ok   ▄   Cancel ▄                         │
└────────────────────────────────────────────────────────────────┘
```

`Tab`/`↑`/`↓` move between fields, `←`/`→` change a choice, typing edits a text or
number field, `Enter` on a field walks to the buttons, and `[Ok]` starts the run.
`Esc` or `[Cancel]` closes the dialog without starting. The interface list holds only ports
that have a cable: a port without one binds the source addresses to nothing, and the record then
says `0 bound source addresses` while looking like a slow broker.

Everything the run cannot discover for itself is asked here, once, and the values win over the
run file: a run file says what to measure, not whose numbers these are or against what. The broker
name and version, the source addresses, and the restart policy all come from this dialog, and the
record, the results directory and the process the sampler reads follow them.

When ssh to the broker needs a password, a password field appears between `Restart broker` and the
buttons; it is kept in this process only and never written to the run file.

Two settings belong to the stand rather than to the machine, which is why they are asked
for at every start instead of being remembered in the run file:

- **the source addresses** are created as the first thing `[Ok]` does, from the values on the screen,
  and only the ones this process created are removed when it exits. A machine that already carried
  some of them keeps those: the tool takes back what it added, not what it found;
- **the restart policy** decides whether the broker is restarted before each scenario. A set run
  without restarts is a different instrument from one run with them, and the record says which it
  was.

The screen refuses to start with no interface carrying a link, with an empty broker name or version,
or with `restart broker` on and the broker host not answering ssh without a password. A missing
address is not a refusal: creating it is part of starting.

The interface names change when a cable moves to the other port of the same machine, and that is
not a fault to be repaired by hand - the list is what has a link at that moment.

While it runs, a second window watches it - and, given the run file, also starts it, stops it and
files the result, so a set can be run from one window and watched from another:

```bash
./xmq_runner --view --run ../runs/2026-11-18-1729-xmq1.1.2.run.py
```

The screen takes `<run-dir>` and the broker from the file's own `--out` and `--server`, so nothing
has to be typed twice and nothing can disagree with the file the run is executed from. Watching a
bare directory - `--view ../results/raw/Bench/XMQ/1.2.1/<run file>/<time>` - is read-only and contacts nothing outside this
machine.

Keys: `s` start, `x` stop, `f` file the result, `q` quit. Each of the three asks for a `y` first,
because none of them can be undone from the screen - a set is forty minutes, an interrupted set is
not filed, and filing replaces that version's whole directory under `results/Bench/`.

A start is detached in its own session, with its output in `<run-dir>/run.log`, so it outlives the
screen and a stop reaches `xmq_scn` and the scripts around it together, not just the first process.
The run's pid is kept in `<run-dir>/.stand.pid`: a second screen, or the same one reopened, attaches
to the run already going instead of starting another.

## Watching a set while it runs

`xmq_runner --view` reads what the run itself writes into its output directory and shows it live.
It is a watcher: it starts nothing, and it is not on the run's path.

```bash
xmq_runner --view <run-dir>           # full screen
xmq_runner --view <run-dir> --once    # one status, for a script or a log
```

The table shows one test at a time - a full set is five scenarios of several minutes each, and all
of them at once stops being readable by the second. It follows the test that is running; `left` and
`right` choose one by hand, and `up`, `down`, `PageUp`, `PageDown`, `Home` and `End` walk through
that test's intervals, with the row at the top saying how many are above what is on screen.

The rows come from the `INTERVAL` lines `xmq_scn` writes under `--output runner` (the default for a
set): rate, average and p99 latency, and the client process's CPU and memory. A run made before that
mode existed has none of those lines and shows as `not started`, so watch a set from 1.1.2 or later.

The broker's own CPU and memory come from its `$SYS` topics, read through `xmq_sub` on the broker
host named in the run file: it needs `xmq_sub` in `PATH` and a broker that publishes those topics
(1.1.2 or later). A broker line that reads `xmq_sub exited` means the subscriber died - the broker
restarted under it, or the binary is missing - and the figures stop rather than going stale.

The record carries the same figures on its own, without the runner. `run_scenario_set.py` reads the
broker's `/proc` over ssh whenever it was given a host to log into: the managed runs always do,
and `--existing-broker` does when the broker's host answers ssh without a password, which is how a
FlashMQ or Mosquitto already running on thinker11 is recorded. The process is derived from the
broker name - `xmq_server`, `flashmq`, `mosquitto`, `beam.smp` for EMQX, `java` for HiveMQ - and
named with `--stats-process` for any other. The figures are Linux-only, because they come from
procfs.

Without ssh, XMQ's own topics are the fallback: it subscribes to `$SYS` itself (XMQ only), so an
`--existing-broker` record of XMQ still shows CPU and RSS with no login to its host. A broker with
neither ssh nor those topics records no figures, and the note in the record says which of the three
cases it was.

Wherever the figures come from, the interval table carries them as its last two columns: the
interval's peak RSS in Mb and its mean CPU in percent, and the `Total`, `Average` and `Median` rows
summarise both. Below the table the same samples are printed once more as the scenario's `server CPU
mean/peak` and `server RSS peak`.

The bench scenarios enable `auto_reconnect` for publishers and subscribers, so a broker that drops a
client under load no longer ends the run. What it does instead is recorded, in the summary and in the
record:

```
Reconnects: publishers=N subscribers=M
```

A non-zero count is part of the result: the run finished, but the broker did not keep every client,
and the rate and latencies should be read with that in mind rather than as an undisturbed run.

## What it refuses to do

- **It does not invent a systemd unit.** A managed run looks the unit up on thinker11 by broker
  name (for example `xmq_server` for XMQ) and refuses to start if none exists; pass
  `--systemd-unit` to name one explicitly. Build and install the version on thinker11 first
  (`cmake . && make -j8 install` in `~/workspace/xmq`) and run `./initial_setup thinker11` once.
- **It does not run two sets at once.** `xmq_scn` already running means exit 1.
- **It does not leave another broker on 1883, and does not hide that it stopped one.** Another
  active unit, or a stray process left from `~/.local/bin`, would own 1883 and the record would
  name a version that was never running. It is stopped before the run, through `systemctl` when
  the unit owns it (`Restart=always` brings a killed process back), and the record gets a note
  saying so. `--keep-other-brokers` turns that into a refusal instead, naming the process.
- **It does not file a failed set.** Non-zero exit leaves the logs in `results/raw/` and prints
  the tail of the record.
- **It does not call `run_scenario_set.py` directly.** Do not reimplement the invocation: the
  record's version, Host line and restart command all come from the flags above, and a hand-built
  call has produced records that named the wrong version.

## When it fails

| Symptom | Meaning | What to do |
|---|---|---|
| `no systemd unit on thinker11 has 'xmq' in its name` | unit missing or named differently | pass `--systemd-unit NAME` |
| `<host>:1883 never accepted` on every scenario | the service failed to start or another broker owns 1883 | `systemctl status xmq_server` and `journalctl -u xmq_server` on thinker11 |
| `xmq_scn is already running` | another set is in progress | wait or `pgrep -af xmq_scn` |
| `another broker is running ... would answer on 1883` | `--keep-other-brokers` in use, another broker owns the port | drop the flag to have it stopped, or stop it yourself |
| `did not carry a pub/sub round-trip` | broker came up but not serving | read `~/.local/var/log/xmq/xmq_server.log` on thinker11 |
| `No extension authenticates` in the broker log | initial setup not completed or extension config missing | run `./initial_setup thinker11` and read the log notes |
| `WARNING: N address(es) ... need 29` | source addresses not bound | bind them to the port with a link and an address: `./make_ip_addresses.py --iface <iface> --subnet 10.1.1 --first 150 --count 29`, and pass `--nic <iface>` to the run |
| LAN hosts do not answer, internet works | addresses were added to a `NO-CARRIER` port; its metric-0 route blackholes `10.1.1.0/24` | remove those addresses from the down port, bind them to the port with a link, pass `--nic <iface>` |
| scenario prints no `p50` line | run aborted mid-way | look at `<scenario>.log` in the run directory |
| `file_results.py refused the record` | XMQ record has a failed scenario; a campaign missing one is not filed | fix the failure and rerun the set; the record stays in `results/raw/` |

Preflight is reported, not enforced, and its output is graded:

| Level | Meaning |
|---|---|
| `FAIL` | a required limit is wrong; fix the host before trusting the numbers |
| `warn` | suspicious but not decisive |
| `NOTE` | a state this stand is known to run in; the run proceeds |

Two checks on this stand print `NOTE` rather than `FAIL`: the client's
`ports per source address` (55536, below the 60000 the set assumes) and the server's
`NOTRACK rules` when the rules were cleared. Both are expected here — with 29 bound source
addresses the port count is still ~1.6M connections of capacity, far more than the largest
scenario needs — so record them with `--note` and do not reconfigure the host mid-campaign.

## Publishing

Per-version directories are `LoadTest/results/Bench/<version>/`, one per version, replaced whole
on re-test. Home-stand numbers and AWS numbers are different instruments and are never mixed in
one series.
