# Mosquitto and XMQ: capability comparison

**A feature-by-feature comparison of what each broker offers that the other does not, and where their capabilities overlap. Revised 2026-12-17.**

This report compares *capabilities*, not performance, latency or load. The comparison target is **Mosquitto 2.1.x** (`mosquitto.conf(5)`, the 2.1 configuration reference) and **XMQ 1.2.3** (branch `1.2.3`, at `4be9304` plus the uncommitted `max_inflight_bytes` working-tree change). Up to `d9dbbe4`, 1.2.3 was a connection-setup performance release: no configuration surface was added or removed since 1.2.2 — the WSDL classes (`service/*.h`) were byte-identical. After `d9dbbe4`, per-listener `mount_point` was added in `3ed1993` (merged in `4be9304`), closing the largest remaining per-listener gap, and `queue_limits.max_inflight_bytes` was added in the working tree, closing the byte-based inflight gap; every other gap below is unchanged, and the line references were refreshed for the grown `server/Server.cpp` and `server/ClientSession/ClientSession.cpp`. Unlike the first edition of this report, every claim about XMQ below was checked against the source tree rather than against the documentation alone; `path:line` references point at the code that decides the behaviour, and `service/*.h` refers to the WSDL-generated configuration classes. Where a Mosquitto capability has no XMQ counterpart, the absence was confirmed by searching the configuration schema and the enforcement code, not only the manual — that is what "absent" means here. "Not found" still means only that the reviewed sources do not show it.

The comparison covers two products with different shapes: Mosquitto is a single-instance broker with a large configuration surface and a mature client tool set; XMQ is a multi-node broker with an administration UI, a REST API and an in-process extension API, but a deliberately smaller configuration surface. Most of the gaps below are consequences of that choice, not of missing engineering.

## At a glance

| Capability area | Mosquitto 2.1.x | XMQ 1.2.3 |
|---|---|---|
| MQTT protocol | 3.1 / 3.1.1 / 5.0, QoS 0–2 | 3.1 / 3.1.1 / 5.0, QoS 0–2 |
| Transports | TCP, TLS, WebSocket (WS/WSS) | TCP, TLS, WebSocket (`MQTT+WS`/`MQTT+WSS`, `service/CListener.cpp:87`) |
| TLS | Minimum 1.2 or 1.3 selectable, CRL, DH params, PSK, per-listener files | TLS 1.2/1.3 floor selectable (`ssl_keys.tls_version`), CRL, PSK, per-listener cert/key/CA/CRL; no `dhparamfile`, no `tls_engine` |
| Shared subscriptions | Yes | Yes (`$share`, `base/Topic.cpp:32`) |
| Topic aliases | Yes (MQTT 5) | Yes (announced in CONNACK, `server/Server.cpp:2167`) |
| Server resource limits | Global memory and connection caps, keepalive and payload limits | Memory accounting with a ceiling, global client/connection caps, `max_keepalive` with Server Keep Alive, per-session inflight count and bytes, `message_size_limit`, `retain_available` |
| Bridges | Extensive: address lists, round-robin, per-bridge TLS and MQTT options | Address lists with failover, backoff, protocol version, keepalive, max packet size, notifications; no `round_robin` switch (XMQ's list behaves as Mosquitto's `round_robin true`), no lazy start, no split clean-session |
| Per-listener options | Connection limits, certificates, protocol versions, mount point | Security, TLS material, `max_connections`, Unix sockets, PROXY protocol, `mount_point`, `socket_domain`, `max_qos`, `use_username_as_clientid`, `max_topic_alias_broker`; no WebSocket knobs |
| Admin surface | `mosquitto.conf` + `mosquitto_ctrl` | Web UI + REST control API |
| Clustering | None (single instance) | Redis + SQL, session takeover, cluster-wide subscriptions |
| Observability | `$SYS` topics, `mosquitto_ctrl`, `mosquitto_rr` | `$SYS` tree, JSON control API, Prometheus exporter |
| Persistence | Embedded file persistence (`mosquitto.db`), plugins for other stores | External Redis + SQL/MySQL, disabled by default (`server/Settings/Settings.cpp:209`) |
| Client utilities | `mosquitto_pub`, `sub`, `rr`, `ctrl`, `signal`, `passwd`, `mosquitto-tls` | `xmq_pub`, `xmq_sub`, `xmq_con`, `xmq_rr`, `xmq_passwd`, `xmq_query`, `xmq_signal` (plus the `xmq_scn`, `xmq_scn_cluster`, `xmq_runner` load tools); no `mosquitto-tls`-style certificate helper |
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

### 1. Resource limits: inflight ceiling and payload check

Mosquitto can bound the whole process: `memory_limit` (a heap ceiling), `global_max_clients` (sessions, including offline ones) and `global_max_connections` (currently connected clients), `message_size_limit` (publish payload), `max_keepalive` (which also makes the broker return a Server Keep Alive in CONNACK), and `persistent_client_expiration` (a default expiry for persistent clients).

XMQ closed most of those in 1.2.2: `memory_limit` bounds broker-managed message bytes (not process RSS — see `doc/MosquittoGapPlan.md` item 9 for the decision), `global_max_clients`/`global_max_connections` refuse the N+1-th client with a logged reason, `max_keepalive` is announced in CONNACK as Server Keep Alive (`server/Server.cpp:2268`), `persistent_client_expiration` gives a session that never sets one a deadline, and `max_inflight_messages` caps the unacknowledged count per session (`server/ClientSession/ClientSession.cpp:189-194`, clamped against the client's own Receive Maximum; default 128 at `server/Settings/Settings.cpp:289`, against Mosquitto's 20). In 1.2.3, `queue_limits.max_inflight_bytes` adds the byte-based half: outgoing QoS 1 and 2 messages may occupy at most this many payload and topic bytes in flight per session (`base/MessageQueue.cpp:143-160`, read at `server/ClientSession/ClientSession.cpp:196-201`, schema at `xmq.wsdl:100`). Zero, the default, means no limit; messages over the byte window wait rather than drop, and a single message larger than the limit is still allowed through an empty window.

The last part of the Mosquitto list that was a gap closed in XMQ 1.2.3:

- **Payload-only `message_size_limit`** — `server_limits.message_size_limit` landed (`b42be23`): a publish over the limit is refused with the MQTT 5 implementation-specific reason code while `server_limits.max_packet_size` stays the wire-level bound.

`max_queued_messages`/`max_queued_bytes` are **not** a gap: they are per client in Mosquitto, and XMQ applies `queue_limits.max_size`/`max_bytes` to each session (`common/BaseClientSession.cpp:115-117`); the defaults differ (1000 vs 16384 messages), the capability is the same.

### 2. Per-listener options

`CListener` (`service/CListener.h`) now carries `path`, `mount_point`, `max_connections`, per-listener `certfile`/`keyfile`/`cafile`/`crlfile`/`verify_depth`, security fields and PROXY protocol, plus the per-listener `socket_domain`, `max_qos`, `use_username_as_clientid` and `max_topic_alias_broker` fields (XMQ 1.2.3, `57f209c`; a listener-level `max_qos`/`use_username_as_clientid` absent inherits the global `server_limits` one, and `socket_domain` selects the address family for that listener only). `mount_point` was the largest remaining per-listener gap and is now present: the prefix is validated in `ListenerManager` (no whitespace, no `#`/`+`, no leading `$` — `server/Settings/ListenerManager.cpp:106-131`), resolved once at CONNECT and stored on the session (`server/Server.cpp:2997-3000`, `server/ClientSession/ClientSessionData.h:347-348`), attached to every inbound PUBLISH, SUBSCRIBE, UNSUBSCRIBE and the last-will topic before the ACL check (`server/ClientSession/ClientSession.cpp:1862,2289,2381`, `server/Server.cpp:2468-2469`), and stripped from everything delivered to the client (`server/Subscription/SubscriptionManager.cpp:393`, `server/ClientSession/ClientSession.cpp:610`; extensions see the same client-facing topic, `server/ClientSession/ClientSession.cpp:2196`). Shared subscriptions keep their `$share/<group>/` prefix ahead of the mount, system topics (`$SYS`/`$cluster`) are exempt, and cluster links and bridges stay exempt. Still missing compared with Mosquitto:

- **WebSocket knobs** — `websockets_origin` (Origin-header allow-list), `websockets_headers_size`, `websockets_log_level`, `http_dir` (serve files alongside MQTT over an HTTP API listener). None has a `CListener` field.

### 3. Bridge capabilities

XMQ bridges (`service/CBridge.h`, `server/Bridge/Bridge.cpp`) now support local/remote topic prefixes, directions (`in`/`out`/`inout`), `receive_maximum`, `session_expiry_interval`, `tls_use_os_certs`, TLS, `restart_timeout`, `addresses` (a list tried in order, rotating only on failure, keeping the address that worked), `protocol_version` (3, 4 or 5), `keepalive`, `max_packet_size`, `notification_topic` with `$SYS/broker/connection/<id>/state` (`a3db1b6`), and the per-bridge TLS/TCP hardening options `bridge_insecure`, `bridge_alpn`, `bridge_require_ocsp`, `bridge_max_topic_alias`, `bridge_outgoing_retain`, `bridge_tcp_keepalive` and `bridge_tcp_user_timeout` (`38e58e2`, `4798cd6`). The bridge subscription sets MQTT 5 No Local and Retain As Published (`server/Bridge/Bridge.cpp:503-504`), the standard equivalent of Mosquitto's `try_private`; the CONNECT flag itself is not set. Missing compared with Mosquitto:

- **`round_robin` — no gap in behaviour.** The report's earlier claim that Mosquitto "rotates between addresses on every attempt" was wrong: with `round_robin true` (the option's only other value) all addresses are equals and a failed connection is tried at the next one, keeping it until it fails — exactly XMQ's list: tried in order, rotating only on a failed attempt, the working address sticks. The only behaviour XMQ does not reproduce is the `round_robin false` default's *return to the main address* (periodic attempts back to the first address while connected to a secondary). The `round_robin` switch itself is therefore closed as `round_robin true`.
- **Split clean-session control — not a parity item, a feature.** `local_cleansession`/`remote_cleansession` split two different sessions: the remote one (subscriptions and queued messages kept on the remote broker across a dropped link) and the local one (the bridge's own connection state on this broker). XMQ's `clean_session` sets the remote session only (`server/Bridge/Bridge.cpp:462`, `ConnectParameters::m_cleanSession`); it has no local bridge session at all. Adding the split therefore means adding a local-persistence entity for a down bridge — messages queued for an unreachable remote and delivered on recovery — not a second flag. Valuable, but new behaviour, not parity; it stays on the list as a feature candidate.
- **Lazy start** — `start_type` `lazy` (connect on first publish) is not an option; a bridge starts with the broker. Mosquitto's `idle_timeout` belongs to that lazy-start mode and has no XMQ counterpart.

### 4. TLS configuration depth

- **The protocol floor is now selectable** — `ssl_keys.tls_version` sets TLS 1.2 or 1.3, enforced by `Server::applyTlsFloor`/`enforceTlsFloor` on the SSL context SPTK caches for the broker's keys, and re-applied after a certificate change. Mosquitto's floor is never below 1.2 and can be raised to 1.3; XMQ now matches that on the floor.
- **CRL exists, but only as a CONNECT-time policy** — `ssl_keys.crlfile` is enforced by `verifyCertificateIdentity()` (`server/CertificateIdentity.cpp`): the file is re-read, its `nextUpdate` is checked, the whole chain is verified and a revoked certificate fails the CONNECT. It is now also per-listener (`CListener.crlfile`), falling back to the global one.
- **No custom DH parameters** (`dhparamfile`), no `tls_engine`/`tls_keyform`, no `psk_hint`.
- **No cipher selection** — Mosquitto exposes `ciphers`/`ciphers_tls1.3`; XMQ passes SPTK's fixed `SSLSocket::DefaultCipherList` (`server/Server.cpp:632`) and has no deployment setting for it.
- **No `require_certificate` switch as such** — a per-listener `verify_depth` sets `SSL_VERIFY_PEER` on the listener's context (`server/Server.cpp:1341`), which requests a client certificate, but the handshake does not fail when none is sent; the certificate is required only at CONNECT when `identity_field` or `crlfile` is configured, through `verifyCertificateIdentity()` (it throws "Certificate policy requires a peer certificate" — `server/CertificateIdentity.cpp:82-84`). Mosquitto's plain `require_certificate true` without an identity or CRL policy has no direct XMQ equivalent.

### 5. Process management and file layout

XMQ closed most of this in 1.2.2: `--pid-file` writes the id after every command that exits immediately has returned and removes it on stop; `--user`/`--group` drop privileges in `OSService` right after sockets, log and storage are open, group before user, and verify the kernel's work; `include_dir` merges JSON objects key by key with includes overriding the main file; `bind_interface` binds listeners whose `bind_ip` is empty or `0.0.0.0`; `set_tcp_nodelay` became a `Server::tuneSocket` override.

What remains:

- **`log_dest`/`log_type`/`log_facility`/`log_timestamp_format`** — XMQ logs to a single file named by `log_to` (text or JSON `format`), with per-subject log priorities that replace Mosquitto's `log_type` filters. Mosquitto's other destinations (`syslog`, `topic`, `dlt`), its `log_facility` and custom timestamp formats have no XMQ counterpart.

Two Mosquitto switches are not gaps in effect:
- `connection_messages false` is achieved in XMQ by the per-subject log priorities for the `connect`/`disconnect` subjects (`server/Settings/LogSubject.cpp:31-34`).
- `auth_plugin_deny_special_chars` guards against `+`/`#` in a username or client id injecting wildcards into a pattern rule; XMQ's `usableInPattern` (`server/Settings/AclRules.cpp:20-23`) refuses pattern rules for such values — the same guard, applied when `%u`/`%c` is expanded.

### 6. File-based accounts and ACLs

XMQ now has the tool Mosquitto's workflow is built around: `xmq_passwd` (`utilities/PasswordToolMain.cpp`) creates, modifies, deletes, lists, imports (`-i`) and exports (`-e`) accounts, and with `--grant`/`--deny`/`--revoke`/`--list-rules`/`--add-member`/`--remove-member` manages topic-permission groups — through the Control API, so every change is live without a SIGHUP and no direct store write. The importers (`PasswordImport`, `PermissionsImport`) cover Mosquitto password files (`$7$` PBKDF2, plaintext, legacy) and ACL/dynamic-security files.

Two differences from `password_file`/`acl_file` remain:

- **No live file the broker re-reads.** Mosquitto rotates accounts by editing `password_file` and sending SIGHUP. XMQ's store is a database (`database_uri` or SQLite `xmq_users.db`); SIGHUP re-reads the store (`Server::accountsChanged()`), but there is no text file an operator edits with a text editor. For automation the Control API and `xmq_passwd` cover the need; for a hand-edited file, nothing does.
- **`mosquitto-tls`** — a certificate helper with no XMQ equivalent.

### 7. Auxiliary command-line tools

XMQ ships `xmq_pub`, `xmq_sub`, `xmq_con`, `xmq_rr`, `xmq_passwd`, `xmq_query` and `xmq_signal` (`reload|statistics`, reading the pid file and refusing a pid that is not `xmq_server`), plus `xmq_scn`/`xmq_scn_cluster`/`xmq_runner` for load tests. Mosquitto adds on top of its client suite:

- `mosquitto_ctrl` — dynamic security and broker control from the shell; XMQ's equivalent is the REST API and Web UI, with `xmq_passwd` and `xmq_query` covering the shell-side account/admin work, and a full interactive client to the API was deliberately declined (`doc/MosquittoGapPlan.md` item 18).
- `mosquitto-tls` — certificate helper; no equivalent.
- `mosquitto_passwd` — covered by `xmq_passwd`.

### 8. Embedded persistence

Mosquitto persists to a file (`mosquitto.db`) inside the process (`persistence`, `autosave_interval`, `autosave_on_changes`, `persistence_file`, `persistence_location`), with plugins available for other stores. XMQ persists through Redis and SQL/MySQL and is **disabled by default** (`server/Settings/Settings.cpp:208`); a broker without those services is non-durable. This is a different durability model, not an oversight — but it is a real deployment difference for a single small host, and the autosave knobs have no XMQ analogue at all.

### 9. Remaining policy switches

- **`use_username_as_clientid` per listener** — present: `CListener.use_username_as_clientid` (XMQ 1.2.3, `57f209c`), absent inherits the global `server_limits.use_username_as_clientid`.
- **`max_qos` per listener** — present: `CListener.max_qos` (XMQ 1.2.3, `57f209c`), absent inherits the global `server_limits.max_qos`; see section 2.

## What XMQ offers that Mosquitto does not

1. **Clustering.** Nodes share Redis and SQL, take over sessions, and route subscriptions across nodes (`server/Cluster/`); shared subscriptions stay node-local by design (`server/Cluster/ServerNode.cpp:248`). Mosquitto is single-instance by design.
2. **Administration surface.** A Web UI and a REST control API configure listeners, bridges, users, ACLs and clustering at runtime; `--check-config` and SIGHUP reload support it, `xmq_query` asks the broker for state counts from the shell, and `xmq_passwd` edits accounts and ACL rules over that API. Mosquitto has neither at runtime.
3. **Observability.** A `$SYS` tree, a JSON statistics API, per-subject log priorities and a Prometheus exporter (`doc/Prometheus.md`). Mosquitto has `$SYS` and no native Prometheus endpoint.
4. **Extensions.** An in-process C/C++ extension API with a stable loader (`server/Extensions/`), MPL-2.0. Mosquitto's plugin interface is a different model, and its documented auth plugins are commercial.
5. **Webhooks.** Outbound HTTP(S) publication from an extension, with at-most-once delivery.
6. **Client utilities with protocol-version selection and `-D` properties, and a latency trace.** `xmq_pub -l` injects a timestamp that `xmq_sub` snaps on arrival (`utilities/Subscriber.cpp:94-98`); `xmq_scn` drives scripted multi-client load. `mosquitto_pub`/`sub` offer no equivalent of either.

## Reading the gap critically

Mosquitto's configuration surface is larger because a single-instance broker has to solve in configuration what XMQ solves in its platform: accounts in files, TLS per listener, limits per process, plugins for extensibility. Several Mosquitto options therefore have no direct XMQ analogue but also no direct XMQ need — `mosquitto_passwd` is covered by `xmq_passwd` over the Control API, and `enable_control_api` has no reason to exist when the REST API is the control surface.

`mount_point` — multi-tenancy without separate brokers, previously the first item in this list — is now closed (XMQ 1.2.3, `3ed1993`, merged in `4be9304`), and `max_inflight_bytes` — the byte-based half of the inflight ceiling — is closed in the working tree after `4be9304`. The remaining real gaps, in the order they would be closed, are all closed as of the 2026-12-19 revision:

- **`retain_available`** — a one-line policy switch that some regulated deployments require. Closed: `server_limits.retain_available` landed with `78c67d1` (merge `ac0c0c8`); a client that publishes with the retain bit is disconnected.

- **`round_robin`** — closed as `round_robin true`: XMQ's address list already behaves as Mosquitto's `round_robin true` (see §3). The `round_robin false` return-to-main-address remains the only unmatched bridge address behaviour.
- **`socket_domain`** — closed: `CListener.socket_domain` landed with `57f209c`.
- **Per-listener `max_qos`, `use_username_as_clientid`, `max_topic_alias_broker`** — closed with `57f209c`.
- **`message_size_limit` (payload-only)** — closed with `b42be23`.

The remaining items (`websockets_*`, `http_dir`, `ciphers`, `log_dest`/`log_type`, `dhparamfile`, `tls_engine`, `psk_hint`) are compatibility niceties: they smooth migration from a `mosquitto.conf`, and closing them is cheap once the configuration plumbing exists. The split clean-session (`local/remote_cleansession`) is not a nicety but a feature candidate — local persistence for a down bridge — and is tracked as such in `doc/MosquittoGapPlan.md`.

## Provenance and corrections

- **The previous edition (2026-12-09) predated most of 1.2.2's second pass.** Of its "what XMQ does not have" list, the following are now present and are no longer gaps: `memory_limit`, `global_max_clients`/`global_max_connections`, `persistent_client_expiration`, `max_keepalive` + Server Keep Alive, `max_connections` per listener, per-listener TLS material, Unix-domain sockets, `include_dir`, `pid_file`, `--user`/`--group`, `bind_interface`, `set_tcp_nodelay`, `tls_version`, `upgrade_outgoing_qos`, `max_qos`, `queue_qos0_messages`, `check_retain_source`, `retain_expiry_interval`, `use_username_as_clientid`, `max_inflight_messages` (per session, `queue_limits`), `xmq_passwd` (accounts and topic-permission groups), `xmq_signal`, `allow_duplicate_messages`, `allow_zero_length_clientid` + `auto_id_prefix`, `use_identity_as_username`, TLS-PSK, will delay, and the bridge options `receive_maximum`, `session_expiry_interval`, `restart_timeout`, `addresses`, `protocol_version`, `keepalive`, `max_packet_size`.
- The first edition claimed that XMQ "does not ship a comparable client utility suite". That was wrong: `xmq_pub`, `xmq_sub`, `xmq_con`, `xmq_rr`, `xmq_signal` and `xmq_scn` are installed executables, versioned with the broker.
- It listed WebSocket as a differentiator (XMQ present, Mosquitto via `web_listener`); both products support it, so it is not one.
- It described observability for Mosquitto as `mosquitto_ctrl`/`mosquitto_rr`; those are tools, not an export surface. The corrected comparison is above.
- **CRL and certificate-subject identity were listed as absent in an earlier pass of this survey and are not**: `server/CertificateIdentity.cpp` enforces `crlfile` and `identity_field` at CONNECT. They are counted as present here.
- **`max_queued_messages`/`max_queued_bytes` are per client in Mosquitto**, not process-wide; XMQ's per-session `queue_limits` match them, so they are not part of the process-limit gap.
- Absence claims were re-verified against `service/*.h`, `server/` and the settings schema at HEAD `d9dbbe4` on branch `1.2.3`; where a property exists but is never sent, the report says so explicitly.
- A verification pass on 2026-12-15 corrected the claims and the line references: `try_private` is covered by MQTT 5 No Local (`server/Bridge/Bridge.cpp:503`), `auth_plugin_deny_special_chars` by `usableInPattern` (`server/Settings/AclRules.cpp:22`), `connection_messages` by per-subject log priorities (`server/Settings/LogSubject.cpp:31-34`), and `idle_timeout` is a bridge lazy-start option, not an idle connection timeout; Mosquitto's persistence is the `mosquitto.db` file (with plugins for other stores), not SQLite built in. Current HEAD line numbers replace the earlier ones, and `xmq_passwd`/`xmq_query`/`xmq_runner` were added to the utility list.
- **The 2026-12-17 revision moves the target from XMQ 1.2.2 (`e06f72a`) to 1.2.3 (`d9dbbe4`) and changes no conclusion.** 1.2.3's work is the connection-setup path — SPTK's `accept4` with `SOCK_NONBLOCK|SOCK_CLOEXEC` (`sptk5/src/sputil/net/FastTCPServer.cpp:203`), per-listener policy caching, a keyed SipHash for the user-database verification cache, lazy per-connection write buffers and CONNACK properties, a machine-sized connect-completion pool, and a buffered CSPRNG for generated client ids (`server/Server.cpp:2187`) — none of which adds or removes a configuration option. At `d9dbbe4` the WSDL classes were unchanged between 1.2.2 and 1.2.3, so every gap listed here then still stood; only four `server/Server.cpp` line references moved with the file's growth (topic alias `:2114`→`:2163`, Server Keep Alive `:2194`→`:2264`, `DefaultCipherList` `:629`→`:632`, `SSL_VERIFY_PEER` `:1328`→`:1337`).
- **A later 2026-12-17 revision records `mount_point` delivered in `3ed1993` (merged in `4be9304`) and moves the target to `4be9304`.** `CListener` now carries `mount_point`, with validation, CONNECT-time resolution and remap/strip enforcement in the publish, subscribe, unsubscribe, retained-message, last-will and delivery paths, covered by `MountPointTests` (`test/ServerTests/MountPointTests.cpp`) and validation tests in `test/SettingsTests/Settings.cpp`. It is removed from the gap list and from the critical reading; the next gap in order was `max_inflight_bytes`. Line references affected by the merge were refreshed (`server/Server.cpp` topic alias `:2163`→`:2167`, Server Keep Alive `:2264`→`:2268`, `SSL_VERIFY_PEER` `:1337`→`:1341`; `server/ClientSession/ClientSession.cpp` max inflight `:111-116`→`:189-194`; `server/Settings/Settings.cpp` default 128 `:275`→`:287`).
- **A 2026-12-19 revision moves the target from `4be9304` to branch HEAD `4ab1916` and corrects two bridge claims.** The bridge gaps of §3 were re-checked against the tree: `round_robin` is not a behavioural gap — XMQ's list is Mosquitto's `round_robin true`, and the manpage never claimed per-attempt rotation (the earlier edition's "rotates between addresses on every attempt" was wrong); the `round_robin false` return-to-main-address is the only unmatched piece, and it stays as such. `local/remote_cleansession` is reclassified from parity item to feature candidate: XMQ's `clean_session` sets the remote session only, and the local half would mean a new local bridge-persistence entity, not a second flag. `retain_available`, `socket_domain`, per-listener `max_qos`/`use_username_as_clientid`/`max_topic_alias_broker`, `message_size_limit`, bridge notifications and per-bridge TLS/TCP hardening are all recorded as landed (`78c67d1`, `57f209c`, `b42be23`, `a3db1b6`, `38e58e2`/`4798cd6`).
- **A later 2026-12-17 revision records `max_inflight_bytes` delivered in the working tree after `4be9304` (pending commit).** `queue_limits.max_inflight_bytes` (default 0, no limit) caps payload and topic bytes of outgoing QoS 1 and 2 messages in flight per session, queuing further messages behind the window and allowing one oversized message through an empty window (`base/MessageQueue.cpp:143-160`, `server/ClientSession/ClientSession.cpp:196-201`, `xmq.wsdl:100`). It is stored with the other queue limits (`queue_max_inflight_bytes`), exposed on the Server Limits screen and documented in `doc/Sizing.md`; covered by `test/InflightQueueTests.cpp`, settings/configuration checks and the cluster-store row tests. It is removed from the gap list and from the critical reading; the next gap in order was bridge notifications. Line references affected by the change were refreshed (`server/ClientSession/ClientSession.cpp` mount paths `+6`: `:604`→`:610`, `:1856,2283,2375`→`:1862,2289,2381`, `:2190`→`:2196`; `server/ClientSession/ClientSession.cpp` max inflight `:189-194` unchanged; `server/Settings/Settings.cpp` persistence default `:208`→`:209`, default 128 `:287`→`:289`; `common/BaseClientSession.cpp` queue limits `:100-107`→`:115-117`).
- **The 2026-12-19 revision records the landed 1.2.3 work.** Bridge notifications (`a3db1b6`), `retain_available` (`78c67d1`, merge `ac0c0c8`), per-bridge TLS/TCP hardening (`38e58e2`, `4798cd6`), per-listener `socket_domain`/`max_qos`/`use_username_as_clientid`/`max_topic_alias_broker` (`57f209c`) and payload-only `message_size_limit` (`b42be23`) are removed from the gap lists; `round_robin` is reclassified as no behavioural gap and `local/remote_cleansession` as a feature candidate (see Provenance). Target moves to branch HEAD `4ab1916`.

---

*Review date: 2026-12-19. Mosquitto behaviour from the 2.1 `mosquitto.conf(5)` reference; XMQ behaviour from branch `1.2.3` at HEAD `4ab1916`. No independent conformance, load, chaos or security test was performed.*
