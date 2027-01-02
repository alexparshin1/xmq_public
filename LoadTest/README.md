# XMQ MQTT Load Testing Suite

This directory contains scripts and scenario files for use with the `xmq_scn` MQTT load-testing
utility on Linux, FreeBSD and Windows.

The main script is run_load_test.py. If you run it without command line arguments, or with the wrong arguments, it will
print help explaining its command line options.

The run_load_test.py expects the MQTT server running on the localhost or on a remote server. It can simulate multiple
(up to 1M) clients working with such server.

The scenario files can be customized to your requirements. The supplied scenario files are designed to use the approach
described by EMQ team in https://www.emqx.com/en/blog/open-mqtt-benchmarking-comparison-mqtt-brokers-in-2023.

## Recording broker versions with results

Results under `results/` are assembled by hand from `xmq_scn` output plus a few meta
lines. **Include a `Version:` line for every broker**: none of the broker install scripts
here pin a version, so a published latency figure cannot be reproduced later without it,
and a re-run months on may silently compare against a different build. `broker_versions.py`
prints the lines ready to paste:

```
./broker_versions.py                  # brokers on this host
./broker_versions.py -H <host>        # over ssh, e.g. the server host
./broker_versions.py -s EMQX          # one broker only
```

```
Server:   EMQX
Version:  5.8.9
```

The web pages pick the field up automatically and render it as a table column, so no code
change is needed when it is present — and results predating this convention simply show
`-`.

## Environment setup

High connection counts need kernel and per-user limits raised beyond their defaults, or
`xmq_scn`/`xmq_server` will hit `EMFILE`/port-exhaustion errors well short of 1M connections.
`setup/` has drop-in config files for both, on both client and server machines:

- `setup/sysctl.d/mqtt.conf` — file-descriptor, backlog, and TCP buffer/port tuning
  (`fs.nr_open`, `net.core.somaxconn`, `net.ipv4.tcp_mem`/`tcp_rmem`/`tcp_wmem`, conntrack).
- `setup/sysctl.d/port_range.conf` — widens the ephemeral port range
  (`net.ipv4.ip_local_port_range`).
- `setup/limits.d/mqtt.conf` — raises the per-process open-file limit (`nofile`) to match
  `fs.nr_open` above; without this, `ulimit -n` stays at the (typically 1024) default even
  after the sysctl change.
- `setup/nftables.d/xmq-notrack.nft` + `setup/systemd/xmq-notrack.service` — exempt the
  MQTT ports from `nf_conntrack`. **Required on any host running Docker or libvirt**, which
  otherwise cap a run at ~262K connections and stop the host accepting SSH.
- `setup/modules-load.d/nf_conntrack.conf` — loads `nf_conntrack` before `systemd-sysctl`,
  without which the `nf_conntrack_max` settings above fail silently at boot.

**Read `setup/README.md` before the first run on a new host.** It documents each limit, the
exact symptom when it is wrong, and a verification checklist — including two traps that
cost a day of debugging: a `ulimit -n` line in `~/.profile` that silently caps every run,
and `nf_conntrack` packet drops that look exactly like a broker fault.

### Windows client hosts

The same `xmq_runner`, `xmq_scn` and Python helper scripts run natively on Windows; WSL is not
required. The helpers use Python 3 and the OpenSSH client (`ssh.exe`) on `PATH`. Source
addresses are added and removed with `netsh` by `make_ip_addresses.py` and
`remove_ip_addresses.py`; the Windows client normally uses a dedicated subnet such as `10.2.1`
on its Ethernet interface. The Windows dynamic TCP port range is checked by `preflight.py` with
`netsh int ipv4 show dynamicport tcp` (the default range is smaller than the 60000 ports per
source address the bench assumes, which preflight reports as a NOTE). The server tuning in
`setup/` remains Linux-specific; Windows client settings are described on the website's Tuning
page.

Install once per machine (client and server both need this — see `setup/README.md` for the
full command list):

```
sudo cp setup/sysctl.d/*.conf /etc/sysctl.d/
sudo cp setup/limits.d/mqtt.conf /etc/security/limits.d/mqtt.conf
sudo install -D -m 0644 setup/modules-load.d/nf_conntrack.conf /etc/modules-load.d/nf_conntrack.conf
sudo install -D -m 0644 setup/nftables.d/xmq-notrack.nft /etc/nftables.d/xmq-notrack.nft
sudo cp setup/systemd/xmq-notrack.service /etc/systemd/system/
sudo systemctl daemon-reload && sudo systemctl enable --now xmq-notrack.service
sudo modprobe nf_conntrack && sudo sysctl --system
# limits.d takes effect on next login/service start — log out and back in,
# or restart the service, before running a large test. Check ~/.profile too.
```

`run_load_test.py --apply-sysctl` applies a subset of this at runtime for convenience, but
the drop-in files persist across reboots and are the recommended approach for a dedicated
load-test box. See `1M-Connection-Test-Plan.md` section 4 for the role-specific values
(client vs. server) these numbers are drawn from, and `results/` for measured
per-connection memory costs.

### Secondary bind IPs must not collide with other traffic

`make_ip_addresses.py` statically assigns a range of local IPs (default `--subnet`/`--first`/
`--count`) for `xmq_scn` to bind clients across. What "don't collide" requires depends on
where the client box lives:

- **Shared LAN** (office/home network, as opposed to an isolated AWS VPC): the chosen range
  **must** be excluded from your router's DHCP pool first. Otherwise some addresses in the
  range can already be leased to other live devices (phones, laptops, etc.): the peer server
  resolves that IP to the *other* device's MAC instead of yours, so replies silently vanish
  instead of coming back to `xmq_scn`. This shows up as a confusing, intermittent subset of
  connections stalling or timing out with no obvious server-side cause — see incident
  2026-07-25, three conflicting IPs out of 29 caused ~10% of connects to hang.
- **AWS VPC** (see `AWS-Setup.md` and `1M-Connection-Test-Plan.md` section 3): there's no
  router or DHCP pool to exclude anything from — secondary private IPs are a static
  allocation you control within your own subnet. The equivalent failure mode there is
  different: AWS's hypervisor drops all traffic for a secondary IP that isn't explicitly
  registered on the instance's ENI first, no matter what `ip addr add` did locally (that
  registration step is what `AWS-Setup.md` walks through). The only DHCP-style collision risk
  on AWS is picking a range that's already statically assigned to a *different* instance in
  the same VPC — avoid that by choosing from a range you know is unused in your subnet.

`make_ip_addresses.py` pings each candidate address before claiming it and skips (with a
warning) anything that's already answering, which catches the shared-LAN case above (and a
same-VPC collision on AWS) — but it's only a best-effort, point-in-time check: a mobile
device that's asleep at setup time and wakes mid-test won't be caught, and it does nothing
for the AWS ENI-registration requirement, which is a separate step regardless. Excluding the
range from DHCP (LAN) or registering it on the ENI (AWS) is the actual fix in each case; the
ping check just catches the LAN scenario earlier instead of surfacing as a mysterious
load-test failure.

## Contents

- `run_load_test.py` — main entry point; runs `xmq_scn` against a scenario file.
- `make_ip_addresses.py` / `remove_ip_addresses.py` — add/remove the secondary bind IPs
  `run_load_test.py` needs to spread client connections across source addresses.
- `init_environment_aws.sh` — example environment variables (server host/port, client subnet)
  for a given client VM; source it before running `run_load_test.py` to avoid repeating flags.
- `setup/sysctl.d/`, `setup/limits.d/` — OS tuning drop-in files, see "Environment setup" above.
- `1M-Connection-Test-Plan.md` — full runbook for the 1M-connection scenario: topology,
  instance sizing, and multi-VM setup.
- `AWS-Setup.md` — per-instance AWS runbook for registering secondary IPs on the ENI so the
  hypervisor doesn't drop their traffic.
- `emqx/`, `mosquitto/`, `nanomq/` — install and config files for running the same scenarios
  against these brokers for comparison.
- `Load Testing.run.sh` — the standard run file shipped with `xmq_runner`; its `scenarios`
  array selects the six standard scenarios in order. A run file lists its scenarios directly,
  and the broker, credentials and client source-address parameters come from a named profile in
  `~/.config/xmq/xmq_runner/xmq_scn.settings` (format `{"current_profile": "...", "profiles":
  [{"name": "...", ...}]}`). Every tool accepts `--profile NAME`; without it, `XMQ_SCN_PROFILE`
  is used, otherwise the file's `current_profile`. `XMQ_ENV` (default `Bench`) selects the
  results tree `~/xmq_runner/results/<env-name>/`.
- `results/` — `AWS/<version>/` and `Bench/<version>/`, one file per test; see
  `results/README.md`. Every version needs both before it is released.
- `file_results.py` — files a scenario-set record into `results/`.

`stand_run.py` and `run_scenario_set.py` accept `--settle SECONDS` to pause after each scenario
before the next one. Run files carry the same value as `--settle`, edited as "Wait after
scenario" in `xmq_runner --edit`. A pause is useful after a large connection test when sockets
are still in `TIME_WAIT`, which otherwise makes the next connection ramp time out.

## Repeatable comparison runs

Run every broker against the same standard six scenarios and the same scenario settings. Record the broker
and `xmq_scn` versions; the exact client flags; the broker's effective listener, thread, queue,
authentication and persistence settings; the Redis settings used by the persistent scenario;
the host OS and kernel; CPU affinity; the client source address range; and NIC drops. Restart
the selected broker before each scenario, with the other brokers stopped. Start the persistent
scenario with empty storage and all other scenarios with persistence disabled. The run record
should contain each scenario's result and duration, plus the total set execution time.

Compare runs on the same host with matching settings. Use the home bench to detect regressions
before spending time on AWS; publish only AWS measurements. A failure or an incomplete scenario
is a result to investigate, not a latency value to include in a comparison.

### AWS test hosts

Both AWS hosts are **c5n.4xlarge** (16 vCPU): the broker and the load client. Every published
measurement in `results/AWS/` was taken on that size, and a run on another size is not comparable
with them. Check the types with `aws ec2 describe-instances` before a campaign - the campaign
driver refuses to start if either host is anything else.

The broker was changed to c5n.2xlarge on 2026-10-25 and measured that way on 2026-11-02; those
numbers are labelled as such where they appear and are not part of the comparable series. Changing
an instance's type is an explicit decision, not housekeeping.

### Scenario isolation and cluster connections

`xmq_scn` automatically prefixes every published topic and subscription filter with
`<generator-hostname>:<random-UUID>/`. The namespace is created once per process,
shared by publishers and subscribers, retained on reconnect, and printed in results.
Client IDs receive the same prefix to prevent concurrent runs from disconnecting
each other when they reuse `id_prefix` and index ranges.
Shared subscriptions keep `$share/<group>/` syntax, with both group and filter
isolated. Separate runs therefore perform independent Fan-In/Fan-Out measurements.

Each client group accepts `client_index_start` (default `0`) and a `servers` array:

```json
{
  "client_index_start": 1000,
  "client_count": 1000,
  "topics": "topic/$clientIndex",
  "servers": [
    { "hostname": "broker1", "port": 1883 },
    { "hostname": "broker2", "port": 1883 }
  ]
}
```

Clients select a server by their zero-based local position modulo the server count,
independently for publishers and subscribers. The index start affects topic
substitution and client ID suffixes, not server selection or latency bookkeeping.
List entries inherit omitted credentials from the group's `server`, or the scenario's
`server`. Without a list, the existing single-server selection applies.
For 500,000 Connections across 12 endpoints, set publishers' `client_count` to
500000 and list all 12 endpoints: the first eight receive 41,667 clients each and
the remaining four receive 41,666 each.
