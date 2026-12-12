# Listening on a Unix-domain socket

XMQ 1.2.2 and later. Requires SPTK 5.6.24. POSIX only: a `path` on Windows is refused.

A listener can serve MQTT over a Unix-domain socket instead of a TCP port. That is how a
same-host client or a container sidecar reaches the broker without opening a network port, and
how a deployment grants access through filesystem ownership instead of an IP allow list or a
certificate. The permissions on the socket file are the access control: the kernel refuses a
connect from a process that may not write to the file, before the broker sees anything.

## Configuration

A listener names a port or a path, never both and never neither. `path` replaces `port` and
`bind_ip`:

```json
"connections": {
    "listener": [
        {
            "name": "Local socket",
            "protocol": "MQTT",
            "path": "/run/xmq/mqtt.sock",
            "threads": 1,
            "enable": true
        }
    ]
}
```

The socket file is created by `bind()` at start, with the broker's umask applied to it, and is
removed when the broker stops cleanly. Who may connect is therefore decided by the file's owner,
group and mode together with the directory's search permission - set those deliberately, for
example a directory owned by the broker's group with the socket mode `0660`, rather than relying
on a default umask.

A Unix-domain listener always has one accept thread whatever `threads` says: a socket path can
be bound by one socket only, so there is nothing for a second thread to accept on.

| Setting | On a socket listener |
|---|---|
| `protocol` | `MQTT` only. `MQTT+SSL` and `MQTT+WSS` are refused. |
| `certfile`, `keyfile`, `cafile`, `crlfile`, `verify_depth` | Refused. |
| `proxy_protocol` | Refused unless `none`: a PROXY header carries an Internet address, and a Unix socket has none. |
| `whitelist` | Refused: an IP allow list cannot judge a Unix-domain connection. |
| `bind_ip` | Refused: a Unix-domain socket has no IP address to bind. |

Each of these is refused rather than ignored, by `--check-config`, by a start, and by the
control API alike: a setting that silently does nothing is worse than one that is rejected.

## The path

- It must be **absolute**. A relative path is refused.
- Its **directory must exist** before the broker starts. The broker does not create it.
- It must fit the platform's socket path limit - 107 bytes on Linux. A longer path is refused
  with its length in the message.
- On Windows a `path` is refused outright: there is no peer-credential mechanism to log, and
  Mosquitto does not offer this there either.

## A socket file that already exists

A start that finds a file at the path refuses it and names the path, its owner (`uid` and user
name) and its modification time:

```
Listener Local socket (MQTT) cannot listen on socket /run/xmq/mqtt.sock: the socket file
already exists, owned by uid 1000 (alexeyp), last modified 2026-12-12T12:13:08. It may belong
to a running broker; remove it yourself if no broker is listening on it. The file is not removed
automatically.
```

The file is never unlinked automatically. Unlinking a socket that a live broker is listening on
takes that broker off the air - new clients can no longer find it, while its existing clients
know nothing. If the broker stopped without cleaning up (a `SIGKILL`, for instance), remove the
file yourself and start again.

## Connecting a client

Any MQTT client that can open a Unix-domain socket connects by path. The XMQ command-line
utilities take `--unix <path>` in place of `--host` and `--port`:

```console
$ xmq_sub --unix /run/xmq/mqtt.sock -t sensors/1
$ xmq_pub --unix /run/xmq/mqtt.sock -t sensors/1 -m 21.5
$ xmq_con --unix /run/xmq/mqtt.sock
```

TLS and automatic reconnect are not available on such a connection: a socket file is already
confined to this machine, and a reconnect plan is built from a host and a port. A drop stays a
drop, and the application reconnects when it chooses.

A library client opens the socket itself - `mosquitto_pub --unix /run/xmq/mqtt.sock`, or a few
lines of Python with `socket.AF_UNIX`. The MQTT traffic is the same as on a port; nothing about
the protocol is different, only how the connection is established.

## Who connected

A Unix-domain connection has no peer address to log. At the debug log level for
`server_connections` the broker logs the peer's credentials instead - `uid`, `gid` and, on
Linux, `pid` from `SO_PEERCRED` (`getpeereid()` on the BSDs and macOS). That is a log line for
the operator, not an authorization decision: the kernel already enforced the socket file's
permissions before `accept()`, and the listener's ordinary MQTT authentication still applies at
CONNECT. There is no UID-to-account mapping setting, deliberately - access on this listener is
what the file's owner, group and mode say, visible to `ls -l`, not a second policy hidden in
the broker's configuration.

Per-listener security (`allow_anonymous`, `protocol_versions`, `max_connections` and the rest)
applies to a socket listener exactly as to a port listener; the listener is identified in log
lines by its path, as a TCP listener is by its port.

## Limits

- One broker process per socket path, and one accept thread.
- The path length limit above is the filesystem's, not the broker's to relax.
- After a hard kill the socket file remains and the next start refuses it, as described above.

## Troubleshooting

| Symptom | Cause |
|---|---|
| The log says the socket file already exists | A broker is running on that path, or one stopped hard and left the file. Check for a live broker before removing it. |
| `--check-config` refuses the path | Relative path, missing directory, over-long path, or a TCP-only setting (`port`, `bind_ip`, `whitelist`, `proxy_protocol`, a TLS file, an encrypted protocol) on the same listener. The message names the key. |
| A client gets `Permission denied` on connect | The kernel refused it: the client has no write permission on the socket file, or no search permission on its directory. This happens before the broker sees a connection. |
| The file is still there after the broker stops | The broker did not stop cleanly (for example `SIGKILL`). A clean stop removes it. |
