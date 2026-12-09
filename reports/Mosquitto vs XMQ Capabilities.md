# Mosquitto and XMQ: capability comparison

**A feature-by-feature comparison of what each broker offers that the other does not, and where their capabilities overlap. Revised December 2026.**

This report compares *capabilities*, not performance, latency or load. The comparison target is **Mosquitto 2.1.x** (`mosquitto.conf(5)`, the 2.1 configuration reference) and **XMQ 1.2.2** (branch `1.2.2`). Unlike the first edition of this report, every claim about XMQ below was checked against the source tree rather than against the documentation alone; `path:line` references point at the code that decides the behaviour, and `service/*.h` refers to the WSDL-generated configuration classes. Where a Mosquitto capability has no XMQ counterpart, the absence was confirmed by searching the configuration schema and the enforcement code, not only the manual — that is what "absent" means here. "Not found" still means only that the reviewed sources do not show it.

The comparison covers two products with different shapes: Mosquitto is a single-instance broker with a large configuration surface and a mature client tool set; XMQ is a multi-node broker with an administration UI, a REST API and an in-process extension API, but a deliberately smaller configuration surface. Most of the gaps below are consequences of that choice, not of missing engineering.

## At a glance

| Capability area | Mosquitto 2.1.x | XMQ 1.2.2 |
|---|---|---|
| MQTT protocol | 3.1 / 3.1.1 / 5.0, QoS 0–2 | 3.1 / 3.1.1 / 5.0, QoS 0–2 |
| Transports | TCP, TLS, WebSocket (WS/WSS) | TCP, TLS, WebSocket (`MQTT+WS`/`MQTT+WSS`, `service/CListener.cpp:73`) |
| TLS | Minimum 1.2 or 1.3 selectable, CRL, DH params, PSK, per-listener files | Fixed floors (1.1 server, 1.2 client trust), PSK, CRL and certificate identity at CONNECT, one certificate set for the whole broker |
| Shared subscriptions | Yes | Yes (`$share`, `server/Subscription/SubscriptionManager.cpp:362`) |
| Topic aliases | Yes (MQTT 5) | Yes (announced in CONNACK, `server/Server.cpp:1575`) |
| Bridges | Extensive: address lists, round-robin, per-bridge TLS and MQTT options | Present; a narrower option set (prefixes, directions, receive maximum, session expiry, OS certs) |
| Server resource limits | Global memory and connection caps, keepalive and payload limits | Per-connection queue caps and `max_packet_size`; no process-wide caps |
| Per-listener options | Connection limits, certificates, protocol versions, mount point | Security policy per listener; no connection or TLS limits |
| Admin surface | `mosquitto.conf` + `mosquitto_ctrl` | Web UI + REST control API |
| Clustering | None (single instance) | Redis + SQL, session takeover, cluster-wide subscriptions |
| Observability | `$SYS` topics, `mosquitto_ctrl`, `mosquitto_rr` | `$SYS` tree, JSON control API, Prometheus exporter |
| Persistence | Embedded file and SQLite | External Redis + SQL/MySQL, disabled by default (`server/Settings/Settings.cpp:201`) |
| Client utilities | `mosquitto_pub`, `sub`, `rr`, `ctrl`, `signal`, `passwd`, `mosquitto-tls` | `xmq_pub`, `xmq_sub`, `xmq_con`, `xmq_rr` (plus the `xmq_scn` load tools) |
| Extension model | Dynamic plugins, commercial auth plugins (Cedalo) | In-process C/C++ extension API (MPL-2.0) |
| License | EPL-2.0 / EDL-1.0 | MPL-2.0 |

## Where the capabilities are equal

The MQTT core does not differentiate the two products, and neither does the transport layer:

- **MQTT 3.1/3.1.1/5.0, QoS 0–2, retained messages, wills, session state** — both brokers implement them.
- **WebSocket transport** — both support MQTT over WebSocket, with and without TLS.
- **TLS and TLS-PSK** — both terminate TLS, and XMQ additionally verifies PSK identities against its shared accounts database.
- **Shared subscriptions** — both implement `$share/<group>/<filter>`. In XMQ a shared group is served by the node that owns the subscription: a `$share/` filter is deliberately not forwarded across cluster links (`server/Cluster/ServerNode.cpp:248`), so groups balance within a node, not across the cluster.
- **Will delay, session expiry, receive maximum, topic aliases** — both implement the MQTT 5 mechanisms behind them.
- **Bridges** — both ship a native MQTT bridge with topic prefixing and direction control.
- **System topics** — both publish a `$SYS` subtree.

The differences therefore start at the operational perimeter: limits, per-listener scoping, bridge tuning, file-based administration, and the set of command-line tools.

## What Mosquitto offers that XMQ does not

### 1. Server-wide resource limits

Mosquitto can bound the whole process: `memory_limit` (a heap ceiling), `global_max_clients` (sessions, including offline ones) and `global_max_connections` (currently connected clients), `message_size_limit` (publish payload), `max_keepalive` (which also makes the broker return a Server Keep Alive in CONNACK), and `persistent_client_expiration` (a default expiry for persistent clients).

One part of that list is **not** a gap: `max_queued_messages` and `max_queued_bytes` are per client in Mosquitto, and XMQ applies `queue_limits.max_size`/`max_bytes` to each session's inflight queue (`common/BaseClientSession.cpp:105,126`). The defaults differ (1000 messages in Mosquitto, 16384 in XMQ), but the capability is the same. What XMQ does not have is the process-wide half:

- **No `memory_limit`** — no heap ceiling and no allocation accounting; a broker that runs out of memory is stopped by the host, not by itself.
- **No global client or connection counters** — `global_max_clients`/`global_max_connections` have no counterpart; only per-listener whitelists and per-session queues exist.
- **No `persistent_client_expiration` default** — session expiry is honoured per client from the MQTT 5 Session Expiry Interval (`server/ClientSession/ClientSession.cpp:765-780`), but a session that never sets one lives until it reconnects.
- **No payload-only `message_size_limit`** — `server_limits.max_packet_size` is announced in CONNACK (`server/Server.cpp:1574`) and enforced on the wire, which bounds the payload indirectly; Mosquitto's separate limit allows the MQTT 5 reason-code flow to complete for an oversized message. This is a small behavioural difference, not a hole.
- **No Server Keep Alive** — `Property::ServerKeepAlive` exists in the protocol enum (`base/Property.h:42`), but no server code ever sets it: `connectAckProperties()` (`server/Server.cpp:1568-1588`) sends Receive Maximum, Maximum Packet Size, Topic Alias Maximum, Retain Available and Wildcard/Subscription Identifier Available — and nothing that clamps a client's keepalive.

This is the largest practical gap for operators: an XMQ broker cannot be given a hard memory ceiling, and it cannot refuse the N+1-th client except on a specific listener.

### 2. Per-listener options

`CListener` (`service/CListener.h`) carries `bind_ip`, `port`, `threads`, `protocol`, `enable` and an IP `whitelist`. Listener-level *security* is per listener (anonymous policy, protocol versions, client-id rules, PSK), and PROXY protocol is supported. What is missing:

- **`max_connections` per listener** — no field and no enforcement; `service/CListener.h` has no occurrence of it.
- **Per-listener TLS material** — the broker loads one `SSLKeys` set (`server/Server.cpp:617-630`) and every `MQTT+SSL`/`MQTT+WSS` listener uses it. Two listeners cannot serve different certificates, which rules out SNI-style multi-tenant setups that Mosquitto supports with per-listener `certfile`/`keyfile`/`cafile`.
- **Unix-domain socket listeners**, `bind_interface`, and per-listener WebSocket knobs (`websockets_origin`, `websockets_headers_size`, `websockets_log_level`, `http_dir`).

### 3. Bridge capabilities

XMQ bridges (`service/CBridge.h`, `server/Bridge/Bridge.cpp`) support local/remote topic prefixes, directions (`in`/`out`/`inout`), `receive_maximum`, `session_expiry_interval`, `tls_use_os_certs` and TLS. Missing compared with Mosquitto:

- **Address lists and round-robin** — a bridge has one `host:port`. Mosquitto can list several addresses and rotate between them.
- **Configurable reconnect backoff** — the interval is a compile-time constant, 500 ms doubling to 30 s (`server/Bridge/Bridge.cpp:31,37,184`). Mosquitto's `restart_timeout` lets the operator choose.
- **Protocol version** — the bridge always connects as MQTT 5 (`server/Bridge/Bridge.cpp:319`); Mosquitto bridges can speak 3.1.1.
- **Per-bridge limits and TLS options** — no `max_packet_size`, no `bridge_insecure`, `bridge_alpn`, `bridge_require_ocsp`, and no configurable keepalive (the client default of 60 s applies, `client/Session.h:42`).
- **Bridge notifications** — no `notification_topic` and no `$SYS/broker/connection/...` state messages for a failed bridge.
- **Lazy/once startup modes** and split local/remote clean-session control.

### 4. TLS configuration depth

- **The protocol floor is fixed and differs by direction**: the server TLS context sets TLS 1.1 as its minimum (`SSL_CTX_set_min_proto_version(..., TLS1_1_VERSION)`, `sptk5/code/src/sputil/net/SSLContext.cpp:145`), and the client-trust path sets TLS 1.2 (`:167`). Neither is configurable. Mosquitto exposes `tls_version` with `tlsv1.2` or `tlsv1.3` as the minimum — its floor is never below 1.2, and an operator can raise it to 1.3.
- **CRL exists, but only as a CONNECT-time policy** — `ssl_keys.crlfile` (`service/CSSLKeys.h:29`) is enforced by `verifyCertificateIdentity()` (`server/CertificateIdentity.cpp:104-127`): the file is re-read, its `nextUpdate` is checked, the whole chain is verified and a revoked certificate fails the CONNECT. This is not a handshake-time CRL and it is broker-wide, not per listener; it works, and the earlier survey was wrong to call it absent. The same function implements `identity_field`, the certificate-subject-to-username check that covers Mosquitto's `use_subject_as_username`.
- **No custom DH parameters** (`dhparamfile`), no `tls_engine`/`tls_keyform`, no `psk_hint`.
- **One certificate set for the broker** (see above), where Mosquitto scopes TLS — including the CRL — to the listener.

### 5. Process management and file layout

- **No `pid_file`**; service managers must track the process themselves.
- **No privilege drop** (`user`/`group` in Mosquitto). XMQ runs as the user that started it; packaging relies on systemd's `User=`.
- **No `include_dir`** or configuration includes: the configuration is one JSON document.
- **No `bind_interface`** (only `bind_ip`).
- **TCP_NODELAY is always on** (`server/Server.cpp:1680`); Mosquitto makes it configurable (`set_tcp_nodelay`). This is a deliberate latency choice, not a missing capability, but it cannot be turned off.

### 6. File-based accounts and ACLs

Mosquitto administers users with `mosquitto_passwd` against `password_file`, and authorization with `acl_file`, and re-reads both on a reload signal. XMQ stores accounts in a users file (`--users-file`, `server/ServerCommandLine.cpp:55`, loaded by `Settings::loadUsersUnlocked`) and in the shared database; the Web UI and the REST API manage them at runtime, and `xmq_server --set-password <account> <password>` writes the file from the shell (`server/main.cpp:366`). A one-time **Mosquitto import** already exists: `PasswordImport` accepts `$7$` PBKDF2 verifiers, plaintext and legacy hashes, and `PermissionsImport` accepts ACL and dynamic-security files; both are exposed by the control API (`server/ControlService.cpp:895,1367`) and the import screen.

What is missing is the standalone tool and the live file: there is no `xmq_passwd`-style utility that creates and edits a users file without running the broker, and no `acl_file` the broker keeps re-reading on reload — an import is a plan applied once. For a Mosquitto administrator this is the most visible workflow difference; for an XMQ deployment with the UI it is not a loss of function.

### 7. Auxiliary command-line tools

XMQ ships `xmq_pub`, `xmq_sub`, `xmq_con` and `xmq_rr` as MQTT clients, plus `xmq_scn`/`xmq_scn_cluster` for load tests; each is documented on the site and in `--help`. Mosquitto adds administrative and diagnostic tools on top of its client suite:

- `mosquitto_ctrl` — dynamic security and broker control from the shell;
- `mosquitto_signal` — send the broker a reload or statistics signal;
- `mosquitto_passwd` — user file management;
- `mosquitto-tls` — certificate helper.

XMQ covers the MQTT client side and request/response; the administrative side is the Web UI and the REST API, which have no shell-native equivalent. `xmq_signal`-style reload exists as SIGHUP handling in the broker, but not as a tool.

### 8. Embedded persistence

Mosquitto persists to a file or to SQLite inside the process. XMQ persists through Redis and SQL/MySQL and is **disabled by default** (`server/Settings/Settings.cpp:201`); a broker without those services is non-durable. This is a different durability model, not an oversight — but it is a real deployment difference for a single small host.

## What XMQ offers that Mosquitto does not

1. **Clustering.** Nodes share Redis and SQL, take over sessions, and route subscriptions across nodes (`server/Cluster/`); shared subscriptions stay node-local by design (`server/Cluster/ServerNode.cpp:248`). Mosquitto is single-instance by design.
2. **Administration surface.** A Web UI and a REST control API configure listeners, bridges, users, ACLs and clustering at runtime; `--check-config` and SIGHUP reload support it. Mosquitto has neither at runtime.
3. **Observability.** A `$SYS` tree, a JSON statistics API, per-subject log priorities and a Prometheus exporter (`doc/Prometheus.md`). Mosquitto has `$SYS` and no native Prometheus endpoint.
4. **Extensions.** An in-process C/C++ extension API with a stable loader (`server/Extensions/`), MPL-2.0. Mosquitto's plugin interface is a different model, and its documented auth plugins are commercial.
5. **Webhooks.** Outbound HTTP(S) publication from an extension, with at-most-once delivery.
6. **Client utilities with protocol-version selection and `-D` properties, and a latency trace.** `xmq_pub -l` injects a timestamp that `xmq_sub` snaps on arrival (`utilities/Subscriber.cpp:94-98`); `xmq_scn` drives scripted multi-client load. `mosquitto_pub`/`sub` offer no equivalent of either.

## Reading the gap critically

Mosquitto's configuration surface is larger because a single-instance broker has to solve in configuration what XMQ solves in its platform: accounts in files, TLS per listener, limits per process, plugins for extensibility. Several Mosquitto options therefore have no direct XMQ analogue but also no direct XMQ need — `pid_file`, `include_dir` and `mosquitto_passwd` are consequences of a file-configured, single-process design.

The gaps that are real regardless of architecture are the ones that bound resources and the ones that fit a multi-tenant listener:

- **Global memory and connection limits** — nothing in XMQ stops one broker from exhausting a host. This is the first item to close.
- **Server Keep Alive and a global keepalive ceiling** — a cheap protocol-level protection that Mosquitto has and XMQ's property set already anticipates.
- **Per-listener TLS certificates and `max_connections`** — needed for a listener that faces a different audience, which is exactly what listener-level security was introduced for in 1.2.2.
- **Bridge backoff and address lists** — the bridge is XMQ's only wide-area link, and a fixed 30 s ceiling with one address is thin for a flaky link.
- **`tls_version`** — the protocol floor is not selectable at all, so a deployment cannot refuse TLS 1.1 on the listener nor require 1.3. (Revocation itself is covered: the CRL and certificate-identity policy at CONNECT is in place.)

The remaining items (Unix sockets, `include_dir`, `pid_file`, `user`, `tls_engine`, `max_qos`, `upgrade_outgoing_qos`, `queue_qos0_messages`, `retain_expiry_interval`) are compatibility niceties: they smooth migration from a `mosquitto.conf`, and closing them is cheap once the configuration plumbing exists.

## Provenance and corrections to the first edition

- The first edition claimed that XMQ "does not ship a comparable client utility suite". That was wrong: `xmq_pub`, `xmq_sub`, `xmq_con` and `xmq_rr` are installed executables, versioned with the broker, with `xmq_scn` for load tests.
- It listed WebSocket as a differentiator (XMQ present, Mosquitto via `web_listener`); both products support it, so it is not one.
- It described observability for Mosquitto as `mosquitto_ctrl`/`mosquitto_rr`; those are tools, not an export surface. The corrected comparison is above.
- **CRL and certificate-subject identity were listed as absent in an earlier pass of this survey and are not**: `server/CertificateIdentity.cpp` enforces `crlfile` and `identity_field` at CONNECT. They are counted as present here.
- **`max_queued_messages`/`max_queued_bytes` are per client in Mosquitto**, not process-wide; XMQ's per-session `queue_limits` match them, so they are not part of the process-limit gap.
- Absence claims in this edition were re-verified by searching `service/`, `server/` and the settings schema for the option name; where a property exists but is never sent (Server Keep Alive), the report says so explicitly.

---

*Review date: December 2026. Mosquitto behaviour from the 2.1 `mosquitto.conf(5)` reference; XMQ behaviour from branch `1.2.2`. No independent conformance, load, chaos or security test was performed.*
