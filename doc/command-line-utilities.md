# Command Line Utilities
This section describes the command-line utilities provided with XMQ for testing and operational tasks.
These four are the MQTT clients; the load-test tools (`xmq_scn`, `xmq_scn_cluster` and `xmq_runner`) are described in the testing documentation.

- [xmq_con](#xmq_con) - Connection tests
- [xmq_pub](#xmq_pub) - Publish tests
- [xmq_sub](#xmq_sub) - Subscribe tests
- [xmq_rr](#xmq_rr) - Request/response
- [xmq_passwd](#xmq_passwd) - Accounts, from the command line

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

`xmq_passwd` creates, changes, deletes and lists the broker's accounts without a browser: it reads
the same configuration and writes the same store - the accounts database, or the users file when no
database is configured - so an account it creates signs in exactly as one created on the **Users**
page. `-f` names the configuration, defaulting to the installed one.

```
# Create an account, or change an existing one (asks for the password twice):
xmq_passwd alice

# From a script: the password comes on standard input and never in the process list:
printf '%s' "$PASSWORD" | xmq_passwd -b alice

xmq_passwd -l                      # list the accounts
xmq_passwd -D alice                # delete one
xmq_passwd -i mosquitto.passwd     # import a Mosquitto password file
xmq_passwd -e exported.passwd      # write every account to one
```

| Option | Meaning |
| --- | --- |
| `-f`, `--configuration-file` | Configuration whose accounts are changed. |
| `-D`, `--delete` | Delete the account named as the argument. |
| `-l`, `--list` | List the account names and exit. |
| `-i`, `--import` | Add the accounts of a Mosquitto-style password file. |
| `-e`, `--export` | Write every account to a password file. |
| `-b`, `--batch` | Read the password from standard input instead of prompting. |

An import copies `$7$` PBKDF2 verifiers as they are, hashes clear-text lines on the way in, and
skips accounts that already exist rather than replacing their passwords: a password file is not an
authority over an account somebody has since changed in the interface. `$6$` and `$argon2id$`
verifiers are reported and not imported where this build cannot check them. An export writes the
same shape with XMQ's own `pbkdf2-sha256$` verifiers, which this tool and another XMQ node can read
and `mosquitto_passwd` cannot.

The last enabled administrator is refused on `-D`, as it is on the **Users** page. Deleting an
account that is signed in does not disconnect the session - MQTT has no message for that - and a
running broker answers CONNECT from its in-memory copy until the accounts are re-read, which is what
`SIGHUP` does.

Exit codes: `0` on success, `1` when the configuration or the store cannot be read, the password is
refused, or the account is missing or is the last administrator. A partially successful import
reports what it refused and exits `1`.
