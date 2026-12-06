# Command Line Utilities
This section describes the command-line utilities provided with XMQ for testing and operational tasks.
These three are the MQTT clients; the load-test tools (`xmq_scn`, `xmq_scn_cluster` and `xmq_runner`) are described in the testing documentation.

- [xmq_con](#xmq_con) - Connection tests
- [xmq_pub](#xmq_pub) - Publish tests
- [xmq_sub](#xmq_sub) - Subscribe tests

## Quick Start

All three utilities connect to a broker with `-h` (hostname, default `localhost`), `-p` (port, default `1883`), `-u` and `-P` (credentials), and `-V` (protocol version `3`, `4` or `5`). A typical session:

```
# In one terminal, start receiving on a topic:
xmq_sub -h broker.example.com -t demo -v

# In another, publish to it:
xmq_pub -h broker.example.com -t demo -m "hello"
```
