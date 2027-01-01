# Command Line Utilities
This section describes the command-line utilities provided with XMQ for testing and operational tasks.
These four are the MQTT clients; the load-test tools (`xmq_scn`, `xmq_scn_cluster` and `xmq_runner`) are described in the testing documentation.

- [xmq_con](#xmq_con) - Connection tests
- [xmq_pub](#xmq_pub) - Publish tests
- [xmq_sub](#xmq_sub) - Subscribe tests
- [xmq_rr](#xmq_rr) - Request/response
- [xmq_passwd](#xmq_passwd) - Accounts, from the command line
- [xmq_signal](#xmq_signal) - Reload and statistics signals, by name
- [xmq_query](#xmq_query) - Count clients, subscriptions or topics matching a criterion
- [xmq_tune](#xmq_tune) - Check and apply Linux host tuning
- [xmq_demo_auth](#xmq_demo_auth) - Demo client for MQTT 5 enhanced authentication

## Quick Start

All four utilities connect to a broker with `-h` (hostname, default `localhost`), `-p` (port, default `1883`), `-u` and `-P` (credentials), and `-V` (protocol version `3`, `4` or `5`). A typical session:

```
# In one terminal, start receiving on a topic:
xmq_sub -h broker.example.com -t demo -v

# In another, publish to it:
xmq_pub -h broker.example.com -t demo -m "hello"
```

## xmq_rr

`xmq_rr` is an MQTT 5 request/response client. It subscribes to a response topic, publishes one
request carrying that topic in the MQTT 5 **Response Topic** property (and optional **Correlation
Data**), prints the replies, and exits.

```
# Ask a service and print its reply:
xmq_rr -h broker.example.com -t services/time/get -e client/replies/42 -q 1

# With a payload and correlation data, waiting up to 30 seconds:
xmq_rr -h broker.example.com -t sensors/calibrate -e replies/calibrate \
       -m '{"offset":0.5}' -C request-4711 -w 30

# As a health check: the exit code is what matters, the reply is not printed:
xmq_rr -t health/ping -e health/replies -w 2 --quiet || echo "no answer"
```

| Option | Meaning |
| --- | --- |
| `-t`, `--topic` | Request topic. Required. |
| `-e`, `--response-topic` | Response topic to subscribe to. Required. |
| `-m`, `--message` | Request payload, empty by default. |
| `-q`, `--qos` | `0`, `1` or `2`; default `0`. |
| `-c`, `--count` | How many replies to wait for; default `1`. |
| `-w`, `--wait` | Seconds to wait; default `10`. |
| `-C`, `--correlation-data` | Correlation data; not sent when empty. |
| `--quiet` | Do not print payloads, only use the exit code. |

The subscription is acknowledged before the request goes out, so a responder that answers at once
does not answer into a subscription that does not exist yet. Exit codes: `0` when at least one
reply arrived, `1` on a connection failure or when none arrived within `--wait`, `2` when `--topic`
or `--response-topic` is missing.

## xmq_passwd

`xmq_passwd` creates, changes, deletes and lists the broker's accounts, and edits topic permissions,
without a browser. Both kinds of verb go through the broker's control interface and are made live
at once: a running broker applies every change to its own state. `-f` names the configuration that
gives the interface's address; `--api-host` and `--api-port` override the address when the interface
is elsewhere.

```
# Create an account, or change an existing one (asks for the password twice):
printf '%s' "$ADMIN_PASSWORD" | xmq_passwd --admin-password "$ADMIN_PASSWORD" alice

# From a script: the password comes on standard input and never in the process list:
printf '%s' "$PASSWORD" | xmq_passwd --admin-password "$ADMIN_PASSWORD" -b alice

xmq_passwd --admin-password "$ADMIN_PASSWORD" -l                      # list the accounts
xmq_passwd --admin-password "$ADMIN_PASSWORD" -D alice                # delete one
xmq_passwd --admin-password "$ADMIN_PASSWORD" -i mosquitto.passwd     # import a Mosquitto password file
xmq_passwd --admin-password "$ADMIN_PASSWORD" -e exported.passwd      # write every account to one
```

Topic permissions are edited through the broker's control interface, with the same verbs the
**Permissions** page uses. One `--grant` or `--deny` takes a group, an action and a topic filter;
`--list-rules` prints one rule per line with the id that `--revoke` takes; an optional group name
after `--list-rules` narrows the list. Membership is changed with `--add-member` and
`--remove-member`:

```
xmq_passwd --admin-password "$ADMIN_PASSWORD" --grant kitchen subscribe 'kitchen/orders'
xmq_passwd --admin-password "$ADMIN_PASSWORD" --deny kitchen publish 'kitchen/#'
xmq_passwd --admin-password "$ADMIN_PASSWORD" --list-rules kitchen
xmq_passwd --admin-password "$ADMIN_PASSWORD" --revoke 42
xmq_passwd --admin-password "$ADMIN_PASSWORD" --add-member kitchen alice
xmq_passwd --admin-password "$ADMIN_PASSWORD" --remove-member kitchen alice
```

These calls sign in as an administrator and ask the broker to make the change, so a running broker
applies them at once: no `SIGHUP` and no local write to the accounts store. The interface's port,
TLS setting and certificate come from the configuration `-f` names; `--api-host` and `--api-port`
override the address. `--ca-file` names a trusted certificate for the TLS port when the configured
one is not available on this machine; `--insecure` skips verification and should be a last resort.
The administrator's name and password are options of `xmq_passwd` itself - the same ones serve
every call - rather than a second configuration file.

| Option | Meaning |
| --- | --- |
| `-f`, `--configuration-file` | Configuration whose accounts are changed. |
| `-D`, `--delete` | Delete the account named as the argument. |
| `-l`, `--list` | List the account names and exit. |
| `-i`, `--import` | Add the accounts of a Mosquitto-style password file. |
| `-e`, `--export` | Write every account to a password file. |
| `-b`, `--batch` | Read the password from standard input instead of prompting. |
| `--grant`, `--deny` | Allow or refuse a group to publish or subscribe on a topic filter. |
| `--revoke` | Remove the rule with the id printed by `--list-rules`. |
| `--list-rules` | List topic rules, optionally for one group. |
| `--add-member`, `--remove-member` | Put an account in a group, or take it out. |
| `--api-host`, `--api-port` | Where the control interface listens; the port defaults to the configured one. |
| `--admin-user`, `--admin-password` | Administrator credentials for the control interface. |
| `--ca-file`, `--insecure` | Trusted certificate for its TLS port, or skip verification. |

An import copies `$7$` PBKDF2 verifiers as they are, hashes clear-text lines on the way in, and
skips accounts that already exist rather than replacing their passwords: a password file is not an
authority over an account somebody has since changed in the interface. `$6$` and `$argon2id$`
verifiers are reported and not imported where this build cannot check them. An export writes the
same shape with XMQ's own `pbkdf2-sha256$` verifiers, which this tool and another XMQ node can read
and `mosquitto_passwd` cannot. Both verbs go through the broker: an import is applied by the same
`UserControl` call the **Users** page makes, and an export asks for the verifiers through the
administrator-only `ExportUsers` operation, because `UserControl list` masks them for the screen.
The exported file is a secret: it carries what the broker checks passwords against.

The last enabled administrator is refused on `-D`, as it is on the **Users** page. Deleting an
account that is signed in does not disconnect the session - MQTT has no message for that.

Every verb signs in as an administrator and asks the broker to make the change. The interface's port,
TLS setting and certificate come from the configuration `-f` names; `--api-host` and `--api-port`
override the address. `--ca-file` names a trusted certificate for the TLS port when the configured
one is not available on this machine; `--insecure` skips verification and should be a last resort.
The administrator's name and password are options of `xmq_passwd` itself - the same ones serve
every call - rather than a second configuration file.

Exit codes: `0` on success, `1` when the sign-in is refused, the password is too weak, the account is
missing or is the last administrator, the import reports a refused line, a permission verb is given
an invalid filter, a missing group or account, or an unknown rule id. The refusal is printed with
the verb that caused it.

## xmq_signal

`xmq_signal` sends one of the broker's two administrative signals, by name, instead of asking the
reader of a script to remember which number stands for what.

```
xmq_signal -p /run/xmq/xmq_server.pid reload       # re-read accounts and extensions, rotate the log
xmq_signal -p /run/xmq/xmq_server.pid statistics   # write the counters to the broker's log
xmq_signal --pid 4711 reload                       # a start that wrote no pid file
```

| Signal | POSIX | What the broker does |
| --- | --- | --- |
| `reload` | `SIGHUP` | Re-reads the accounts from their store, re-reads the extension configuration, and rotates the log. |
| `statistics` | `SIGUSR1` | Writes the current counters to the log, one line per subject. |

| Option | Meaning |
| --- | --- |
| `-p`, `--pid-file` | File written by `xmq_server --pid-file PATH`. |
| `--pid` | The broker's process id, for a start that wrote no pid file. |
| `--force` | Send the signal even when the process is not named `xmq_server`. |

`statistics` exists because the dashboard, Prometheus and `$SYS` answer *now*: a broker whose
publisher queue stood full at 03:14 has nothing left to show about it by morning, while the log
still does. What it writes is the same set of counters, one line per subject:

```
Statistics: clients 1 connected, 0 disconnected, 1 total, peak 1.
Statistics: messages 9812 received, 9790 sent; publishes 4900 received, 4890 sent, 0 dropped.
Statistics: retained 12, stored 4, subscriptions 9.
Statistics: traffic 833120 bytes received, 742180 bytes sent.
Statistics: queues 0 receive, 0 send, 0 delivery.
Statistics: uptime 3600 seconds.
```

Delivery pauses and cluster figures appear only when there were any: a row of zeroes teaches the
reader to skip the line that matters.

A pid file outlives the broker that wrote it, and a stale one names whatever process has since taken
that id - to which `SIGHUP` is most often a request to exit. The tool therefore asks `/proc` what
the process is called and refuses anything but `xmq_server`, naming what it found; `--force` sends
the signal anyway, for a broker started from another name.

Exit codes: `0` when the signal was delivered, `1` when the pid file is missing or holds no process
id, when the process does not exist (`ESRCH`), belongs to another account (`EPERM`), or is not
`xmq_server` and `--force` was not given. On Windows the tool reports that signals are a POSIX
mechanism and exits `1`: there the service control manager and the configuration interface are the
administrative surface.

## xmq_query

`xmq_query` asks a running broker how many clients, subscription records or topics match a
criterion, and prints one number. It is the shell face of the Control API's `CountState`
operation: it signs in, posts the query and prints the answer. The query language, every refusal
and what a count costs are described in [Broker State Query](StateQuery.md).

```
# Clients connected through one listener:
xmq_query --admin-password "$ADMIN_PASSWORD" "SELECT COUNT(clients) WHERE listener = 'tcp:1883'"

# Subscriptions to a tree, whatever the clients in it:
xmq_query --admin-password "$ADMIN_PASSWORD" "SELECT COUNT(subscriptions) WHERE filter LIKE 'sensors/%'"

# Topics under one level:
xmq_query --admin-password "$ADMIN_PASSWORD" "SELECT COUNT(topics) WHERE topic = 'sites/+'"
```

| Option | Meaning |
| --- | --- |
| `-f`, `--configuration-file` | Configuration whose Control API port and certificate are used. |
| `--api-host` | Host the configuration interface listens on (default `127.0.0.1`). |
| `--api-port` | Its port; zero takes it from the configuration. |
| `--admin-user` | Administrator account (default `admin`). |
| `--admin-password` | Administrator password. Required. |
| `--ca-file` | Trusted certificate for the interface's TLS port. |
| `--insecure` | Do not verify the interface's certificate. |

The number goes to standard output on one line, so `$(...)` is the count and nothing else. Exit
code 0 means it was printed; 1 means the query was refused or the interface could not be reached,
with the reason on standard error. A stopped broker is reported as such rather than as a count of
zero.

## xmq_tune

`xmq_tune` checks the host settings a Linux broker needs for high connection counts and can
write and apply them. It is installed with the Linux package; Windows has no sysctl, limits.d or
RPS, and FreeBSD configures its own equivalents, so the tool is not built for those systems.

```
xmq_tune check                       # read-only table of actual and needed values
sudo xmq_tune apply                  # show the changes and ask before applying
sudo xmq_tune apply --dry-run        # show planned changes without root
sudo xmq_tune apply --yes            # apply without asking (required when not a terminal)
sudo xmq_tune apply --interface enp0s3
```

`check` reports `net.core.somaxconn` (at least 32768), `net.ipv4.tcp_max_syn_backlog` (at least
16384), `net.ipv4.tcp_tw_reuse` (exactly 1), `net.core.rps_sock_flow_entries` and RPS on
physical single-queue interfaces when present, login-session and current hard `nofile` (at least
2000000), and `LimitNOFILE` of the installed `xmq_server.service` (at least 2097152). It exits
`0` when everything matches, `1` when a value is below the target, and `2` on an error or invalid
command line.

`apply` needs root and refuses to run as an ordinary user, naming the user it found. It writes
only its own marked drop-in files and keeps values that are already above the target:

| File | Settings |
| --- | --- |
| `/etc/sysctl.d/99-xmq-tune.conf` | Socket/backlog/port-reuse values and `rps_sock_flow_entries` |
| `/etc/security/limits.d/99-xmq-tune.conf` | Soft and hard `nofile` for login sessions |
| `/etc/udev/rules.d/99-xmq-tune.rps.rules` | RPS mask and flow count for the targeted interfaces |
| `/etc/systemd/system/xmq_server.service.d/99-xmq-tune.conf` | `LimitNOFILE`, when the service unit is lower |

A file at one of those paths that is not marked as managed by `xmq_tune` is refused rather than
overwritten. Runtime sysctl values and RPS are applied immediately, so no reboot is needed; the
new `nofile` takes effect in a new SSH login session, and a changed systemd drop-in needs
`systemctl daemon-reload` and a restart of `xmq_server`. `--interface` limits RPS to one named
interface; without it, every physical up interface with one receive queue is selected.

| Option | Meaning |
| --- | --- |
| `-i`, `--interface` | Interface for receive packet steering. Omit to select every physical single-queue interface. |
| `-n`, `--dry-run` | Print the changes apply would make without writing files or runtime values. |
| `-y`, `--yes` | Apply without asking for confirmation. Required when standard input is not a terminal. |

Exit codes for `apply`: `0` when the changes were applied or nothing needed changing, `1` when it
was refused, cancelled or failed, and `2` for invalid usage.


## Demo utilities

### xmq_demo_auth

`xmq_demo_auth` is the demonstration client for the MQTT 5 `AUTH` exchange implemented by the
`demo-auth` extension. It connects with `SCRAM-SHA-256` or `HMAC-SHA256`, prints every challenge
and response, and can re-authenticate on the same connection. The secret is never sent in the
CONNECT packet.

```
xmq_demo_auth -h broker.example.com -p 1883 -u alice -P secret -m SCRAM-SHA-256 --reauth
xmq_demo_auth -h broker.example.com -p 1883 -u alice -P secret -m HMAC-SHA256 --reauth
```

The extension and client live in `demo/auth/`; see `demo/auth/README.md` for the configuration
fragment, both wire protocols and the complete option list.
