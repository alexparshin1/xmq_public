# XMQ snap

`snapcraft.yaml` builds the broker from this tree (vendored SPTK plus XMQ,
with the prebuilt web interface from `debian/prebuilt/react`) and starts it as
a strict-confinement snap daemon.

## Prerequisites

- Snapcraft 8 (the `core24` base) on a host that can run its own build environment.
- `vendor/sptk/` present in this tree (run `debian/vendor-sync.sh` if it is missing).

## Build and install locally

```bash
snapcraft pack
sudo snap install --dangerous xmq-broker_*.snap
```

`network-bind` and `network` are auto-connected from the snap store; for a
local `--dangerous` install connect them if snapd did not:

```bash
sudo snap connect xmq-broker:network-bind
sudo snap connect xmq-broker:network
```

## First start

The snap listens on 1883 (MQTT), 8883 (MQTT+TLS) and 18883 (web interface).
Until the administrator has a password the web interface is reachable on
localhost only. Set the password once and restart the broker:

```bash
printf '%s' 'choose-a-password' | sudo snap run xmq-broker.xmq-server --set-password admin
sudo snap restart xmq-broker
```

Or open `https://localhost:18883` and complete the initial setup there.

Upstream's CLI note still applies: use MQTT clients with credentials, and
disable anonymous access in the configuration before exposing the broker to an
untrusted network.

```bash
snap logs xmq-broker
sudo snap run xmq-broker.xmq-server --check-config
sudo snap run xmq-broker.xmq-server --version
```

## Where state lives

Everything the broker writes is under `/var/snap/xmq-broker/common` (the snap's
`$SNAP_COMMON`):

- `xmq_server.conf` — live configuration
- `xmq_server.conf.template` — rewritten template used by `--reset-configuration`
- `certs/` — TLS certificate and key
- `xmq_users.db` — accounts database
- `backups/` and `traces/` — default data files (XMQ uses `$SNAP_COMMON` when set)
- `logs/xmq_server.log` and `logs/audit.log`

The shipped configuration template is at `$SNAP/etc/xmq/` and is read-only.

## Known limitations of this draft

- The daemon runs as root, as snap daemons do by default; snapd does not yet
  provide a portable `snap_daemon` user for this base in all snapd versions.
- Restart is `restart-condition: always` with snapd's supervision; the
  systemd `Type=notify` handshake is not available through a snap app.
- The log and audit paths are written absolute in the initial configuration.
  If they are changed through the web interface to a bare filename, the broker
  resolves it against the compiled-in `/var/log/xmq` and cannot write it; keep
  them under `$SNAP_COMMON/logs`.

## Publishing

```bash
snapcraft login
snapcraft upload --release=stable xmq-broker_*.snap
```

Register the snap name `xmq-broker` in the Snap Store account before the first upload.
