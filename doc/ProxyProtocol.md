# Listening behind a TCP proxy (PROXY protocol)

XMQ 1.2.2 and later. Requires SPTK 5.6.24.

A TCP proxy that relays MQTT - HAProxy, nginx's `stream` module, Envoy, a cloud load balancer -
makes every connection look like it came from the proxy. The PROXY protocol carries the
client's real endpoints in a header the proxy prepends to the connection, and a listener that
expects that header reads it before MQTT or TLS starts. The advertised address becomes the
connection's address: the session, its log lines, the per-listener allow list, the management
interface and the statistics all see the client, not the proxy.

## Configuration

Per listener, alongside its port, protocol and allow list:

```json
"connections": {
    "listener": [
        {
            "name": "Behind HAProxy",
            "protocol": "MQTT",
            "bind_ip": "10.0.0.5",
            "port": 1883,
            "threads": 4,
            "enable": true,
            "whitelist": "10.1.0.0/16, 10.2.0.0/16",
            "proxy_protocol": "v1"
        }
    ]
}
```

| Value | Meaning |
|---|---|
| `none` (default) | No header is read; the connection starts with MQTT or TLS bytes. |
| `v1` | One ASCII line (`PROXY TCP4 ...\r\n`) is read before the protocol starts. |
| `v2` | The binary header is read; it also carries the TLS version and common name when the proxy terminates TLS. |

The version must match what the proxy sends. A listener set to `v1` that receives the binary
header, or a listener set to `v2` that receives a text line, refuses the connection: the
mismatch is a configuration fault that is meant to be seen, not a format to work around. Bytes
that are not a header at all are refused the same way. The broker never guesses whether a
header is present, which is why the setting is a listener property and not detection.

The header is read off the raw socket before TLS is set up, so the proxy's bytes never reach
the handshake. The proxy may send the header and the first application packet in one write; the
broker consumes exactly the header and leaves the rest of the stream to MQTT or TLS.

The wait for a header is three seconds for the whole header, not per byte. A client that
connects and says nothing, or sends a byte at a time, is disconnected rather than holding the
listener.

## Allow lists and trust

On a listener with `proxy_protocol` set, the allow list filters the address the header names.
The address of the proxy itself is not checked, because the header is read before the list is
applied.

**Set `proxy_protocol` only on a port that only the proxy can reach.** Anything that can open
that port can claim any address the allow list admits. Bind the listener to the interface the
proxy connects from, or firewall the port to the proxy's address; the allow list then says
which *clients* the proxy may relay, and the firewall says which *proxies* may connect.

A proxy that sends `LOCAL` (v2 health checks) or `UNKNOWN` (v1) says it knows nothing about the
client; such a connection keeps the proxy's own address.

## Limits

- The advertised client must be IPv4. The listeners and their allow lists are IPv4 only; a
  header naming an IPv6 client is refused rather than admitted under the proxy's address.
- The header must be the first bytes of the connection. A proxy that speaks a readiness
  handshake of its own before the header cannot be used on this listener.
- One header per connection, read once. A proxy that multiplexes several clients onto one
  server connection cannot use the PROXY protocol here; each client needs its own connection.

## Troubleshooting

| Symptom | Cause |
|---|---|
| The first connection is refused and the log says the first bytes are not a PROXY header | `proxy_protocol` is set on a listener whose clients do not send one, or the proxy is not configured to send it on this backend. |
| The log says the listener expects v2 but received a v1 line (or the reverse) | The configured version differs from the proxy's `send-proxy` / `send-proxy-v2` setting. |
| Connections close after about three seconds | The proxy connects but does not send the header, or sends it after its own readiness check. |
| Every client is refused by the allow list | The list holds the proxy's address; it must hold the clients' addresses. |
| A client is admitted but the session shows the proxy's address | The header was `LOCAL` or `UNKNOWN`, or the listener is not the one the proxy connects to. |
