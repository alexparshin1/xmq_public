# Command Line Utilities
This section describes the command-line utilities provided with XMQ for testing and operational tasks.
These four are the MQTT clients; the load-test tools (`xmq_scn`, `xmq_scn_cluster` and `xmq_runner`) are described in the testing documentation.

- [xmq_con](#xmq_con) - Connection tests
- [xmq_pub](#xmq_pub) - Publish tests
- [xmq_sub](#xmq_sub) - Subscribe tests
- [xmq_rr](#xmq_rr) - Request/response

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
