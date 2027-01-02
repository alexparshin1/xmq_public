# Plan: close the feature gap with HiveMQ

Purpose: what HiveMQ Platform has and XMQ does not, verified against this tree, and an
ordered list of work items to close the gap. This is a planning document, not a manual page.

Baseline used for verification (2026-12-25):

- **XMQ** — tree at `VERSION.txt` 1.2.4 (unreleased; commit `ee4aa63`), SPTK 5.6.26.
  Everything said "XMQ today" is checked against source or docs in this repository.
- **HiveMQ Platform** — HiveMQ Enterprise MQTT Broker 4.58 (latest docs; 4.55 LTS), which is
  what the vendor's site and documentation describe as the full product. HiveMQ Community
  Edition 2026.6 is a single-node broker without clustering, Control Center or Enterprise
  Extensions, so features named below are Platform features unless stated otherwise and must
  not be attributed to CE. Commercial Platform features are licence-gated; HiveMQ Data Hub
  also has a restricted free mode.

## What this plan is not

- **HiveMQ Edge** (OPC UA, Modbus, Siemens S7, Beckhoff ADS, EtherNet/IP, BACnet/IP adapters,
  UNS modelling) is a separate gateway product, not a broker capability. It is out of scope.
- **HiveMQ Cloud** (managed hosting), **HiveMQ Swarm** (commercial test tool) and compliance
  certifications (ISO/IEC 27001, SOC 2 Type II, TISAX) are service or organisational
  offerings, not code features. They are not items below.
- **A different persistence/HA architecture is a decision, not an item.** HiveMQ stores
  replica-count copies on the nodes; XMQ keeps sessions, queues and retained state in a
  shared Redis/SQL store that is also the cluster arbiter. Configurable replica count,
  hot-standby and split-brain self-healing belong to that architecture. If local replication
  is ever wanted, it needs its own design document; this plan treats the shared-store model
  as given and lists only the features missing around it (backup/restore, rolling upgrades).
- The large connector catalogue is deliberately **demand-driven** here: see item 14 and the
  scope decision already recorded in `doc/Tasks-1.2.1.md`.

## Corrections to the earlier comparison

The first comparison was written from partially outdated material (vendor pages and the
November report `reports/Comparison of MQTT Brokers for the Company.md`, which reviewed an
XMQ 1.1.1 tree). Verified against the 1.2.4 tree, these claims were wrong or too broad:

| Earlier claim | Verified state |
|---|---|
| XMQ has no WebSocket transport | Wrong for 1.2.4. Listeners `MQTT+WS` and `MQTT+WSS` exist (`xmq.wsdl` protocol enumeration, `server/ClientSession/WebSocketTransport.cpp`, `test/ServerTests/Connection_WebSocket.cpp`). |
| XMQ has no LDAP / JWT / HTTP auth integrations | Wrong for 1.2.4. Optional extensions ship: `extension/ldap` (LDAP/Active Directory), `extension/jwt` (RS256/ES256/HS256, `jwks_url`, OIDC-style claims, group mapping), `extension/http-auth`, `extension/user-database`. |
| XMQ has no OAuth/OIDC beyond JWT | Partly wrong. `extension/jwt` verifies tokens issued by OIDC providers via JWKS and maps claims to groups; it is not an OAuth authorization server. Token introspection/revocation for `jwt` is delivered (item 12); what is still missing is federation of the management login (item 6). |
| XMQ has no ready-made Kafka / database connectors | Outdated. `extension/webhook` exports through SQL rules to `http_sink`, `db_sink` (PostgreSQL, MySQL, Oracle, SQLite, MSSQL) and `kafka_sink`; `kafka_source` imports Kafka records to MQTT; optional SQLite-backed persistent delivery, dead-letter topic, sink JSON Schema validation. |
| XMQ has no Prometheus / observability adapter | Partly wrong. Prometheus `/metrics`, `/healthz`, `/readyz`, JSON logs and `$SYS` exist (`doc/Prometheus.md`). OpenTelemetry metrics/logs export (3(a)), per-node metric history (3(b)) and node-local alert rules with UI and Prometheus gauges (3(c)) are delivered (`doc/OpenTelemetry.md`, `doc/Prometheus.md`); the missing parts are cluster aggregation, cluster-wide history replication and tracing. |
| XMQ has no Kubernetes operator / Helm tooling | Wrong for 1.2.4. `operator/` is a Kubernetes operator with CRD, cert-manager support, certificate-rotation rollout and a Helm chart (`operator/chart/`); mixed-version rolling upgrades are delivered (item 11), with the safe full-stop path kept for jumps outside the compatibility window. |
| XMQ clustering is "in progress", or a masterless cluster | Outdated wording. The cluster is implemented (`doc/Cluster.md`, `server/Cluster`): one active coordinator elected through the shared Redis, leases, TLS links, session migration, shared subscriptions and retained replication, up to 50 nodes, L4 load balancer without affinity. Its limits (shared Redis/SQL dependency, mixed-version links only within the compatibility window) are real and listed below. |
| XMQ persistence is Redis only | Outdated. 1.2.4 adds SQLite, PostgreSQL and MySQL backends through the same `StorageBackend` interface (`storage/SQLStorage.cpp`); Redis remains the cluster backend. Persistence is off by default. |
| XMQ is limited to under 500K connections | Too strong. 500K is the scenario size in the published benchmark; the project docs state up to one million concurrent clients on one node. The 500K/1M figures are project claims and benchmarks, not a guarantee for this plan. |
| Control Center and REST API are simply absent from XMQ | Too broad. XMQ has a web interface for configuration and live monitoring and a JSON-over-HTTPS control API (including `GetClientSessions`, `CountState`, `GetStatistics`). Cluster-wide history, trace recordings, backup/restore, granular admin roles and an OpenAPI/REST description remain missing (items 3–7); client actions are delivered as item 2. |
| XMQ has no Data Hub | Partly wrong. Ingress JSON Schema validation (`xmq_publish_schemas.json`) and export-side SQL rules with schema validation exist; there is no policy engine (data/behaviour policies), Protobuf, transformations or modules (item 8). |
| HiveMQ has Sparkplug "out of the box" | Overstated. Sparkplug-aware broker behaviour is a separate Apache-2.0 **Sparkplug Aware Extension**, and the Sparkplug validation/fan-out module belongs to HiveMQ Data Hub, which needs a Data Hub licence for modules. The base broker claims Sparkplug compatibility. |
| HiveMQ features apply to its Community Edition | Must be split by edition. CE is a single-node Apache-2.0 broker without clustering, Control Center or Enterprise Extensions. LDAP/AD, RBAC, audit log, cloud connectors and MQTT add-ons belong to the commercial Platform or Enterprise tiers; Cloud Starter and Lab plans have narrower sets (`hivemq.com/pricing`). |
| Both sides support MQTT 5 without qualification | True for the protocol versions (3.1/3.1.1/5.0). MQTT 5 enhanced authentication (`AUTH` packet, challenge/response, re-authentication) is delivered on the 1.2.5 tree — item 12. |

The vendor's 200M-connections/1M-messages-per-second and 99.999% figures are vendor
benchmarks, not independent results; XMQ's own published benchmarks are also project data.

## Verified parity — not gaps

These are present on both sides, with the XMQ caveat named. Do not re-list them as missing.

| Area | XMQ 1.2.4 (verified) | Notes / limits |
|---|---|---|
| MQTT | 3.1, 3.1.1, 5.0; QoS 0/1/2; retained; wills incl. Will Delay Interval; wildcards; shared subscriptions; topic aliases; user properties; message expiry; request/response; subscription identifiers; session expiry; server keep-alive; duplicate control; receive maximum; maximum packet size |  |
| Transports | TCP, TLS, WebSocket, Secure WebSocket, per-listener TLS and protocol/security policy, PROXY protocol v1/v2, Unix-domain sockets | No MQTT over QUIC (HiveMQ has none either). |
| Bridge | MQTT bridge to XMQ and other brokers; per-topic QoS; `restart_timeout`; address list failover; protocol version 3/4/5; keepalive; packet-size cap; TLS options; `bridge_require_ocsp` | No topic rewrite and no transit through a second bridge (documented limitation). |
| Persistence | Redis (persistent/durable modes), SQLite, PostgreSQL, MySQL (1.2.4); `ack_after_store`; `clean_start`; `persistence.uri` | Off by default; SQL backends are single-node (`capabilities.cluster = false`). |
| Cluster | Up to 50 nodes; coordinator election/leases in shared Redis; TLS-only internode links; session migration on reconnect; shared subscriptions across nodes per MQTT rules; retained replication with revisions; cluster-offline state on storage loss; L4 load balancer without session affinity | Requires shared Redis and shared PostgreSQL/MySQL accounts DB; a node cannot fall back to its own Redis; mixed-version links only within the compatibility window (same major version, at most one minor apart), incompatible peers refused. |
| Authentication | SQL user database; LDAP/Active Directory; JWT/OIDC token validation (`jwks_url`); HTTP auth service; mTLS with `identity_field`; TLS-PSK; CRL file; MQTT 5 enhanced auth (`AUTH` packet, challenge/response, re-authentication); `jwt` token recheck, deny-list and RFC 7662 introspection; OCSP stapling on listeners, per-connection client OCSP check and automatic CRL fetch (item 13) |  |
| Authorisation | Groups + ordered allow/deny topic rules per subject (user, group, anonymous), wildcard filters, template filters; Mosquitto ACL import | No per-listener ACL rules (documented limitation). |
| Management UI | React web interface on 18883: dashboard with a single metric-history chart selectable by clicking the live metric and active alerts, alerts rule editor, sessions with actions, listeners, TLS keys, persistence, limits, logging, users/groups, topic permissions, cluster configuration, extensions, data integrations, Prometheus, OpenTelemetry, audit log settings, import from Mosquitto; JSON control API with bearer token | No audit viewer, cluster-wide history, trace, backup or granular admin roles. |
| Observability | Prometheus `/metrics`, `/healthz`, `/readyz`, `$SYS` topics, `GetStatistics`, `CountState` queries, JSON logs, log subjects/levels, JSON log shipping/stack in `docker/observability`; OpenTelemetry metrics/logs export, per-node metric history in the configuration database (`xmq_metric_history`, Dashboard chart), node-local alert rules (`xmq_node.alerts_json`, Dashboard Active alerts, `xmq_alert_*` gauges) | History and alerts are node-local; no cluster-wide aggregation, no cluster-wide history replication, no tracing. |
| Data integration | `message_export` / `log_export`; SQL filters/projections; HTTP(S), DB and Kafka sinks; Kafka source; persistent SQLite queue; dead-letter topic; ingress JSON Schema validation (`xmq_publish_schemas.json`); export schema validation | Export side is not a broker policy engine; ingress schema config is file-based and needs a restart; no Protobuf. |
| Extensions | C ABI: observer, authenticator, authorizer, message tap, log tap, sink, source; shipped LDAP, JWT, HTTP auth, user DB, webhook/data integration; SDK helper `new-extension.py` | Extensions are shared libraries loaded into the broker process (crash/blocking caveat documented). |
| Tooling | `xmq_con`, `xmq_pub`, `xmq_sub`, `xmq_rr`, `xmq_passwd`, `xmq_signal`, `xmq_query`, `xmq_scn`, `xmq_runner`, `xmq_scn_cluster`; Mosquitto import | No broker-level backup tool. |
| Deployment | Linux `.deb`/`.rpm`, FreeBSD pkg, Windows installer, Docker image, systemd service with watchdog, Kubernetes operator + Helm chart + cert-manager | Operator supports XMQ 1.2.x from 1.2.1; compatible `spec.version` changes roll one pod at a time (item 11), full-stop path kept only for jumps outside the compatibility window. |
| Licence | MPL-2.0, source available; free binary packages | HiveMQ CE is Apache-2.0 single node; full Platform is commercial. |

## Gaps, in priority order

Priority basis: first the functions that block enterprise operation and compliance (tier 1),
then data quality and industrial-IoT features (tier 2), then cluster/security hardening
(tier 3), then demand-driven connectors (tier 4). Each item names what HiveMQ has, what XMQ
has today, where the work lands, its size in **unknowns** (not days — the 1.2.2 retrospective
in `doc/MosquittoGapPlan.md` shows a field plumbed end to end is one unknown and about 1–2
agent hours, while new wire behaviour is three to five and an unfamiliar API is unbounded
until read), and what "done" is observable as.

### Tier 1 — enterprise operations and compliance

---

#### 1. Audit log

**HiveMQ:** enabled by default; one line per audit event in `<HiveMQ Home>/audit/audit.log`
(daily rotation, `audit.<yyyy-MM-dd>.log` archives), with time/time zone, user, IP, node,
source and event. Events cover Control Center and REST API actions: login success/failure,
logout, forced disconnect, session delete, subscription add/remove, backup create/restore/
download, trace recording create/stop/download/delete, Data Hub schema/policy/script/module
changes, diagnostic archive, licence changes. ESE adds a structured security access log.

**XMQ today:** no audit log. The general logger (`logging`, `LoggingControl`, JSON format) is
operational output with configurable subjects, not a separately retained admin-action record.
`doc/Cluster.md` still lists "administrative permissions, an audit trail, historical metrics
and alerts" under open 1.0.1 tasks.

**Why it matters:** every compliance review asks for attribution of administrative and
security-relevant actions; without it, incidents cannot be reconstructed and admin actions
cannot be separated from noise.

**Where it lands:**

- new `server/AuditLog.{h,cpp}`, a writer with append-only semantics, rotation and
  permissions (file or SQL table, configurable), called from the control service rather than
  from the general logger.
- call sites in `ControlService` (or a helper wrapping each operation): `Login` success and
  failure, `ServerControl` start/stop, `ListenerControl`, `LimitsControl`,
  `PersistenceControl`, `UserControl`, `UserGroupControl`, `PermissionsControl`,
  `SSLKeysControl`, `ClusterControl`, `ExtensionControl`, `LoggingControl`, `PrometheusControl`,
  `SettingsControl`, `BridgeControl`, `InitialSetupControl`; later trace, backup and client
  actions from items 2, 4, 5.
- configuration schema in `xmq.wsdl`/settings and the web UI: enable, path or database URI,
  keep days; each node records its own node name/address in cluster mode.
- explicit failure policy: a failed audit write must not silently succeed; decide fail-closed
  for security-relevant operations and document it.

**Sizing:** 2–3 unknowns (event schema and call-site coverage; failure and rotation policy;
cluster view). Small-to-medium.

**Done when:** with audit enabled, a failed login, account add/modify/delete, permission
grant/revoke, listener change, server stop/start and cluster join/leave each append one
record naming time, user, source address, node, operation and target; records survive a
broker restart; daily rotation leaves dated files; `--check-config` accepts the settings and
refuses bad values; a unit test asserts each event and the failure policy.

**Delivered (2026-12-25, in progress on the 1.2.4 tree):** `server/AuditLog.{h,cpp}` writes
JSON lines through SPTK's `FileLogEngine` with daily rotation to timestamped archives, optional
retention, and owner-only permissions (`audit.log` under the logs directory by default); the
`audit` section and `AuditControl` (with the Configuration → Audit screen) manage `enabled`
(default true), `path` and `keep_days` (default 0). `ControlService` records login success and
failure, accounts, groups, permissions, listeners, server start/stop/reload, limits, persistence,
logging, Prometheus, web interface, setup, extensions, bridges, TLS material and PSK entries,
imports, account exports, audit settings and accepted cluster actions. The policy is fail-closed:
the control service opens and rotates the audit file before a change and refuses the action when
it cannot, and sign-in fails when its success record cannot be written. `AuditLogTests` and
`XMQ_AuditLogTests` cover record shape/escaping, append across restart, daily rotation, retention,
invalid destinations, login events, administrative actions and the fail-closed policy;
`ConfigurationFileTests` covers defaults and `--check-config` refusals. One deviation from the
text above is deliberate: storage is a local file only (no SQL table), matching the machine-local
nature of the file path and HiveMQ's file log. The client socket address is available through
SPTK's `HttpAuthentication` (the peer address, or the `Remote-Ip` header from a loopback proxy),
and every record carries it as `source_address`, including failed sign-ins with no Authorization
header; `node_address` remains the node's own advertised address.

---

#### 2. Client administration actions

**HiveMQ:** Control Center and REST API list/search client sessions with advanced filters,
show session, subscriptions and attributes, and can disconnect a client (with or without its
will), delete/invalidate its session, and add/remove subscriptions for it.

**XMQ today:** `SessionsScreen.jsx` is read-only: prefix search, limit, a table with client
id / connected at / online / persistent / queued count / subscription count. The Control API
has `GetClientSessions`, `GetSubscriptions`, `GetStatistics`, `CountState`; no operation
disconnects a client, deletes a session or changes subscriptions. A session owner is
cluster-wide, so the node receiving a command may not hold the session.

**Why it matters:** day-to-day operation of a fleet needs kicking a misbehaving device,
clearing a stuck persistent session and fixing a subscription without waiting for the
client to reconnect.

**Where it lands:**

- new operations in `xmq.wsdl` and `ControlService`: disconnect (optionally publish will),
  delete/invalidate session, list a client's subscriptions, add/remove a subscription.
- cluster routing: resolve the session owner via the session ownership key
  (`session_<clientId>_owner`) and use the existing cluster link request mechanism
  (`$CLUSTER/request/...`) to reach the owner; when offline, mutate the shared store through
  the node's lease/membership rules.
- `ClientSession` internals: forced close path, will publication, queue and session-record
  removal in `StorageBackend`; races with a concurrent reconnect or session migration.
- `SessionsScreen.jsx`: row actions with confirmation; admin token.
- emit audit events (item 1).

**Sizing:** 3–4 unknowns (cluster ownership routing; race with reconnect/migration; session
deletion in shared storage; UI and permissions). Medium.

**Done when:** disconnecting a connected client returns success, the client's TCP session
closes and its will is published when requested; deleting a persistent session removes its
record and queued messages and a clean reconnect creates a fresh session; an action sent to
a non-owner node of a two-node cluster acts on the owning session; every action is refused
for a non-administrator and recorded in the audit log (once item 1 is in).

**Delivered (2026-12-25, on the 1.2.4 tree):** `xmq.wsdl` and `ControlService` add
`ClientControl` with `disconnect` (optional `publish_will`), `delete_session`,
`list_subscriptions`, `subscribe` and `unsubscribe`; `SessionsScreen.jsx` adds confirmed
Disconnect / Disconnect with will / Delete / Subscriptions actions and a subscription editor.
`server/ClientControl.h` and `Server::applyClientControl` implement the local actions on
`ClientSession`/`ClientSessionManager`/`StorageBackend`: disconnect closes the TCP connection
and publishes or suppresses the will; session deletion clears the queue, subscriptions and
session record, queued message records, QoS 2 ids, owner marker and node link; subscriptions
update the live session and persistent record. In a cluster `Cluster::clientControl` routes
through the `$CLUSTER/request/client_control` request/response path to the owner named by the
session ownership key, or claims an orphan session and applies the action to its stored
session/record when the owner is gone. `ControlService::authenticate` now refuses non-admin
and disabled accounts for every operation, and mutating client actions are audited as
`client.disconnect`, `client.delete_session`, `client.subscribe` and
`client.unsubscribe`. Coverage: `XMQ_ClientControlTests` (disconnect with/without will,
persistent session deletion offline and connected, subscription actions, audit records,
non-admin refusal) and `XMQ_ClusterTests.clientActionsRouteToTheOwningNode`.

---

#### 3. Historical metrics, cluster-wide monitoring and alerts

**HiveMQ:** Control Center v2 (4.55 LTS) gives overview graphs and detail charts with up to
72 h of metrics; since 4.57 metric history is stored and replicated across the cluster so a
crashed or removed node's history remains available; the Node Details page (4.58) shows
per-node health, extensions, CPU/memory/disk/network; queued and dropped message breakdowns
with reasons; client event history (Enterprise); browser notifications area. Prometheus
metrics, JMX and InfluxDB are available through monitoring extensions; there is also a
commercial Distributed Tracing Extension.

**XMQ today:** `doc/Prometheus.md` and `doc/OpenTelemetry.md` document the pull endpoint and
the push export; the broker keeps a per-node metric history in the configuration database
(`xmq_metric_history`, charted on the Dashboard) and evaluates node-local alert rules
(`xmq_node.alerts_json`, state on the Dashboard and in `xmq_alert_*` gauges). `$SYS` is per node
by explicit decision (`doc/Cluster.md`: "`$SYS` is local to each node. A cluster-wide `$SYS` will
not be implemented."). What remains missing is cluster-wide aggregation and cross-node history
replication, plus notification channels beyond the log; no TLS or per-metric filtering on the
scrape endpoint.

**Why it matters:** without history an incident cannot be investigated after the fact; a
cluster needs one view across nodes; operations expect Prometheus/OTel/Loki integration and
charting with thresholds.

**Where it lands:**

- OpenTelemetry metrics/logs export (OTLP) as an extension or built-in exporter: reuse the
  counters already exposed by `server/Prometheus.cpp`/`SystemStatistics`; add OTLP settings
  and the UI fields.
- Broker-side time-series history: decide storage (per-node ring files or shared
  storage), resolution and retention (HiveMQ uses 72 h); node metrics already sampled in
  `SystemStatistics`; replicate with cluster state; expose through the Control API and load
  in `DashboardScreen.jsx` charts and a new Nodes view (live membership is in `ClusterScreen`).
- Threshold/alert rules (metric, condition, duration) evaluated on the node or coordinator;
  state visible in UI and via Prometheus; at minimum alert events enter the log/audit.
- Keep `$SYS` local as decided; do not change it.

**Sizing:** split. (a) OTLP export: 2–3 unknowns. (b) history store + cluster replication +
UI charts: 4–5 unknowns, storage design first. (c) alert rules/notification state: 2–3
unknowns. Large overall.

**Done when:** the UI shows CPU, memory, connections, publish rates, queued and dropped
messages over a selectable window (at least 24 h); stopping a node does not lose its recorded
history; an OTel collector receives XMQ metrics and logs and a Grafana/Loki stack renders
them; a configured threshold creates a visible active alert and a clear event when it
resolves; the Prometheus scrape output remains compatible.

**Delivered (2026-12-25, on the 1.2.4 tree), item (a) only:** `server/OtlpExporter.{h,cpp}`
pushes the same `SystemStatistics` and host figures the Prometheus endpoint answers to a
collector's `/v1/metrics`, and, when the log side is on, the broker's log lines as OTLP log
records to `/v1/logs`, protobuf-encoded, with no protobuf dependency: the encoder is a small
writer in the exporter. `OtlpLogBridge` sits in front of the log engine and takes the lines at
or above `log_min_priority`; the `[OTLP] ` self-skip keeps the exporter's own failure lines out
of the push. The `otlp` configuration section and `OtlpControl` (with the Configuration →
OpenTelemetry screen) manage `enabled`, `endpoint` (`http://`/`https://`, CA file verified,
never skipped), `interval_seconds` (5–86400, first push one interval after start), Basic
`username`/`password` (kept as text, masked in the interface), `logs_enabled` and
`log_min_priority`; log lines flush on their own five-second cadence from a 4096-record queue
that drops the oldest first. The Prometheus listener is untouched: pull stays pull, push is
additive. Items (b) history and (c) alert rules remain open.

**Delivered (2026-12-26, on the 1.2.4 tree), items (b) and (c):** the broker records its own
figures in its configuration database, in one table `xmq_metric_history` with one row per node
and sample and one column per metric: host CPU and memory, the broker counters, the queues,
published/dropped counts and byte totals. A row is written every five minutes with a committed
SQL insert, so it survives a broker restart and a system crash; `node_id` and `ts` (epoch
seconds) form the key, keeping each node's rows apart in a shared PostgreSQL or MySQL
configuration database, and rows with `ts < now - 24 hours` are removed at start and after each
sample. `MetricsHistory::read` answers a window over the table, oldest first, so a chart of the
last hours shows what a stopped node recorded before it stopped. `HistoryControl` now carries
only `enabled` (the old `history.path` and `history.keep_hours` file keys are accepted and
ignored), and `GetMetricsHistory` returns the samples. The dashboard's Metrics history section
shows one chart of one selected metric; live metrics that have stored history are underlined
links, and clicking one switches the chart to that metric (gauges plot sampled values, counters
plot per-second rates between neighbouring samples), over a 1/3/6/12/24 h window the reader picks; the chart rereads the recorded window every five minutes while the page is visible.
`AlertEngine` watches the same
figures: rules name a metric, a condition (`above`/`below`) and a threshold, with a required
`duration_seconds` of at least 5 seconds (the check interval) the condition must hold for; the
figures are checked every 5 seconds, a rule fires once the duration has held, writes a warning
to the log, and clears - writing an info line, both prefixed
`[Alerts] ` - when the condition stops holding or its figure is no longer measured. `AlertControl`
(with the Configuration → Alerts screen) and `GetAlerts` carry the rules and the states; the
dashboard shows the firing rules in an Active alerts section, and the Prometheus endpoint gains
additive `xmq_alert_state`, `xmq_alert_value` and `xmq_alert_since_seconds` gauges when rules
are configured - one HELP and TYPE per family, and a scraper without rules parses unchanged
output. Rules and history are local to the node: the history lives in the configuration
database's `xmq_metric_history` table (per-node rows, not cluster aggregation), and the alert
rules are stored only in the node's row in the same database (`xmq_node.alerts_json`) - the
configuration file never carries them, and a node without that database refuses the save. Both
are off by default, `$SYS` stays node-local and the pull endpoint's existing metrics are
untouched.

---

#### 4. Trace recordings and diagnostic archives

**HiveMQ:** Control Center and REST API create trace recordings filtered by client id, topic
and MQTT packet types, write a human-readable file, support stop/download/delete, and bound
each recording by start/end time. The Diagnostic Archive bundles configuration, system data,
logs and metrics, node-by-node and cluster-wide, for support.

**XMQ today:** the extension ABI has `message tap` and `observer` capabilities
(`extension/README.md`), and `message_export`/`event_logger` exist, but there is no built-in
per-client/per-topic live trace recorder with bounded output and download, and no diagnostic
archive. Debug log levels exist but are global and cost throughput.

**Why it matters:** production support needs a targeted capture of one client's traffic
without flooding logs or restarting the broker.

**Where it lands:**

- trace facility: filter set (client id, topic filter, packet types), bounded recorder with
  rotation and max size/duration, activation only when a session exists; a first version can
  live as an extension using the existing tap, but the filter check must sit where it costs
  nothing when no recording is active, and the control surface (start/stop/list/download)
  belongs in `ControlService`/UI.
- diagnostic archive: bundle redacted configuration, node identity, version, logs, current
  stats, cluster membership, extension settings summary (secrets removed) and recent history
  (the item 3 metric history table, rendered as `metrics-history.jsonl`); zip creation and
  Control API/UI download.
- audit events for create/stop/download/delete.

**Sizing:** 3–4 unknowns (hot-path filter cost; output format and bounds; secret redaction;
cluster aggregation). Medium.

**Done when:** a recording filtered by client id/topic captures matching packets with
timestamps and ends at its configured duration or size; a broker with no recording active
shows no measurable regression in the relevant message scenario; the downloaded archive
opens as one zip, names node/config/version and contains no passwords, private keys or
tokens; both actions are listed in the audit log.

**Delivered (2026-12-28, on the 1.2.4 tree):** `server/TraceManager.{h,cpp}` records matching
packets (client id, MQTT topic filter, packet-type subset) as one-line-per-packet plain text
in a data-directory trace file with per-recording max duration (5–86400 s) and max size
(1 KiB–100 MiB) bounds; the broker hot path does one relaxed atomic load per packet and no
work while no recording is active. `xmq.wsdl` and `ControlService` add `TraceControl`
(start/stop/list/delete/download) with the `manage_extensions` permission and audit
events `trace.create`/`trace.stop`/`trace.delete`/`trace.download`; `TracesScreen.jsx` and
`TraceManagerTests`/`DiagnosticArchiveTests` cover it. `server/DiagnosticArchive.{h,cpp}`
packs a redacted ZIP (configuration and account-database dumps with secrets removed, node
identity/version, logs, current stats, recent history, metrics-history.jsonl) through
`GetDiagnosticArchive` with the `backup` permission and an audit `diagnostic.download`
event; `DiagnosticArchiveScreen.jsx` covers the UI. Remaining from this item: the archive is node-local (no cluster-wide bundle)
and the redacted archive is data only, not a restore format.

---

#### 5. Backup, restore and cluster recovery

**HiveMQ:** backup and restore from Control Center or REST API, one compressed file
containing persistent sessions, subscriptions, queued messages and extension data; restore
into a running cluster since 4.9 with documented conflict resolution (newest retained wins,
existing session not overwritten, subscriptions added, queued messages appended, newest
session attribute wins); a Recovery Tool rebuilds a backup from node data folders; a backup
aborts if topology changes during export.

**XMQ today:** persistence via `StorageBackend` (Redis for cluster; SQLite/PostgreSQL/MySQL
single node in 1.2.4). No broker-level export/import, no conflict resolution or live import,
no documented recovery procedure beyond backing up Redis/SQL with their own tools. Manual
DB restore is whole-store and needs downtime; it cannot merge.

**Why it matters:** DR, migration between hosts/backends and safe upgrades. Cluster state in
shared Redis/SQL does not remove the need for a consistent snapshot an operator can restore
to a chosen version.

**Where it lands:**

- a portable backup format defined at the record-type level (sessions, subscriptions, queued
  messages, retained messages, extension/instance metadata), independent of storage keys, so
  SQL and Redis backends can both export it; enumerate through `StorageBackend::forEach` and
  session records rather than raw key dumps.
- snapshot consistency: either briefly stop/quiesce writes or define a consistent point
  (cluster epoch/term), and abort on topology change as HiveMQ does.
- restore into empty and running brokers with a documented conflict table; command-line tool
  and Control API/UI; audit events.
- cluster recovery path: Redis/SQL backups plus broker-level import; document an operator
  runbook before building an extra recovery binary.

**Sizing:** 4–5 unknowns (portable format across backends; consistency without downtime;
conflict rules; cluster integration; test matrix). Large.

**Done when:** export on a single node, restore into an empty broker and verify a persistent
session with queued QoS 1 messages, subscriptions and a retained message survive; restore
into a running broker resolves each conflict as documented; a backup attempted during a
topology change is cancelled; Redis and at least one SQL backend export/import the same
logical data; `--check-config` and a unit test cover the format/version marker.

**Delivered (2026-12-27, on the 1.2.4 tree):** `server/BackupArchive.{h,cpp}` and
`common/ZipArchive.{h,cpp}` add the two requested artefacts, live consistent backup and stable
hard-overwrite restore. `xmq_server --backup FILE`, `GetBackupArchive` and **Operation → Backup
and template → Make backup** build one compressed ZIP (`manifest.json` format `xmq-backup`,
version 1) carrying the full configuration with secrets, `xmq_node.id`, referenced
TLS/CA/CRL/PSK and extension files, a logical `configuration-database.jsonl` dump read in one
snapshot transaction from all configuration tables (accounts, ACL, cluster credential,
node/listener/PSK/extension/history rows) and backend-neutral `storage-records.jsonl` records
exported through `StorageBackend::forEach` (sessions, queued messages, QoS 2 IDs, ownership,
node links, retained and node records); the web dialog asks for the destination directory and
file name (default `var/lib/xmq/backups` under the installation prefix and a generated name,
served by `GetBackupDefaults`), creates a missing directory and the server writes the archive
there. Live backup pauses MQTT service while snapshotting: client sessions close without wills,
new client connections are refused with the protocol's server-unavailable code, configuration
and metric-history writes stop, pending session and retained-message writes flush, and cluster
links and the control interface stay up. A cluster backup pauses every member through a
request/reply maintenance barrier, aborts and resumes on topological/term change or an offline
member, carries the whole cluster's persistent Redis state (`cluster-state.jsonl`: retained
shards and revision counters, identity, membership, names and node metadata; volatile leases,
liveness, coordinator, term and runtime node records excluded) and each node's local-artefacts
bundle under `cluster/nodes/<node-id>.zip` (configuration, identity, TLS material and extension
configuration). `xmq_server --template FILE`, `GetTemplateArchive` and **Make template** use the
same dialog and build a sanitized standalone deployment ZIP with a fresh node GUID, local SQLite
`xmq_users.db` containing users/groups/ACL with empty password verifiers and no cluster
credential, PSK rows or history, no secrets/private keys/URI credentials and persistence,
cluster, OTLP and Prometheus disabled. The Control API `RestoreBackup` operation and **Restore
backup** UI (file upload plus **Data: Preserve / Restore / Clear**) hard-overwrite configuration
and local files (no merge): Preserve leaves stored data, Restore clears and imports backup
records and retained data, Clear removes stored data. Standalone live restore stops and
recreates the local Server; cluster live restore requires the same cluster ID and topology,
pauses all members, restores shared configuration/storage/retained state, restores each node's
local bundle, reloads and restarts every broker while the cluster rejoins, then resumes all
nodes. Another cluster or new host stays on the offline command: `xmq_server --restore FILE`
works without `-c` (default configuration path; `-c` selects another node), does not read the
broken configuration, hard-overwrites configuration, database, identity, TLS and extension files,
and handles stored data by `--restore-data-mode preserve|restore|clear` (default preserve);
in-place SQLite restore keeps original paths, while a new target directory rewrites material and
SQLite paths beside `-c`. A PostgreSQL/MySQL configuration database needs
`--restore-database-uri`; target storage is `--restore-storage-uri` or the backup's URI. It
imports cluster Redis state too and no longer refuses a non-empty target. The interface exposes
the Backup and Restore page with Backup and Restore tabs, action descriptions, refreshed
generated names, and a restore confirmation dialog showing file path, data mode and the
replacement notice. `ServerControl` adds `pause`, `resume` and
`reload-configuration` actions with Service-page buttons; pause closes clients without wills,
refuses new 3.x/5 connections with `ErrorServerNotAvailable`/`ServerUnavailable`, blocks
configuration changes and resumes automatically if a cluster barrier times out. `BackupArchiveTests`
covers the ZIP format, backup contents, template sanitization, live standalone data modes,
local-artefacts round trip and cluster archive contents; `XMQ_AuditLogTests` covers
`backup.create`, `template.create`, `backup.restore`, `server.pause`, `server.resume` and
`server.reload-configuration`; React `BackupScreen` tests cover live restore; `XMQ_ClusterTests`
covers pause/resume, local-artefact exchange, MQTT refusal and auto-resume; a live two-node
cluster verified backup, restore (Preserve/Restore/Clear), session recovery and node rejoin.
Still open from the original HiveMQ comparison: live merge/conflict resolution (deliberately not
implemented — configuration and data are hard-overwritten), an OpenAPI description and an
external Redis/SQL-native snapshot format (broker-level logical export/import is implemented
for the supported backends). The diagnostic archive remains redacted-only.

---

#### 6. Administrative RBAC and identity-provider login

**HiveMQ:** ESE runs authentication and authorisation pipelines for MQTT clients, the
Control Center and the REST API through realms (SQL, JWT, LDAP, file, OAuth, OIDC, X.509);
permissions are assigned to roles and roles to credentials (RBAC), including fine-grained
Control Center and REST API permissions; an access log records the decisions.

**XMQ today:** the accounts store has users, groups and topic permissions, but the only
administrative privilege is membership of the `Administrators` group
(`gui-react/src/screen/UsersScreen.jsx`: an administrator may change the configuration, a
non-administrator can connect but not administer; `ControlService` calls
`userManager().isAdministrator(username)` at login). There is one class of administrator and
no OIDC/LDAP login to the management interface; the LDAP/JWT/HTTP extensions authenticate
MQTT clients only.

**Why it matters:** least privilege for operators (read-only monitoring vs config vs
security vs cluster vs session admin), separation of duties, and enterprise SSO for the
management plane.

**Where it lands:**

- permission model on `UserGroup`/`UserStore` and `ControlService`: named permissions (read
  state, edit config, edit security, manage users/permissions, manage cluster, manage
  sessions, backup, manage extensions/data integrations); each control operation checks one;
  login result carries the set; `Administrators` keeps full rights.
- UI: hide or disable controls by permission; clear refusal text.
- management identity federation: allow `jwt`/`ldap` (or a configurable authenticator) to
  authenticate a management session and map claims/directory groups to XMQ admin groups; issue
  the existing bearer token after that; no new auth store.
- audit events for permission refusals.

**Sizing:** 3–4 unknowns for RBAC (permission list, enforcement points, UI gating); 2–3 for
IdP admin login and token-to-role mapping. Medium-large.

**Done when:** an account in a read-only role can sign in and call read operations but every
write operation is refused with a message naming the missing permission, and the UI does not
offer it; an administrator can edit roles and assignments; an OIDC token carrying the
configured admin claim signs in without a local password; a directory group maps to an admin
group; refusals and role changes are in the audit log.

**Delivered (2026-12-28, on the 1.2.4 tree):** `server/Settings/AdminPermissions.h` defines
the nine named permissions (read_state, edit_config, edit_security, manage_users,
manage_cluster, manage_sessions, manage_server, backup, manage_extensions); every control
operation in `ControlService` checks its permission through `requirePermission()`, refusals
name the missing permission and are audit-logged, `Login` returns the permission set, and the
web interface hides pages and controls the account may not use. Groups carry named
permissions (edited on the Groups page, audited, applied to live sessions at once);
`Administrators` keeps all of them. The `management_auth` configuration section
(`server/ManagementAuth.cpp`, `service/CManagementAuth.h`) authenticates the management
interface with `local` accounts (default), `jwt`/OIDC (HS256/RS256/ES256, PEM or JWKS,
issuer/expiry/audience checks, configurable username and groups claims) or `ldap`/Active
Directory (LDAPS or StartTLS, user search, mapped group membership); claims and directory
groups map to existing XMQ groups and the bearer token is issued through the existing session
mechanism. `ManagementAuthTests` and `ControlServiceTests` cover it. Not delivered: the OAuth
realms and fine-grained Control Center/REST permissions beyond the nine names; management
identity federation is JWT/LDAP only, no OAuth authorization server.

---

#### 7. Management REST API with an OpenAPI specification

**HiveMQ:** OpenAPI 3.0 REST API (disabled by default, HTTP/HTTPS listeners, authentication
delegated to ESE/SDK) with endpoints for listing/searching clients, disconnect, session
invalidate, backups, diagnostic archives, trace recordings and Data Hub policies/schemas/
modules; machine-readable spec feeds generated clients.

**XMQ today:** a JSON-over-HTTPS RPC control API: `ControlApiClient::post` sends
`POST /<Operation>` with a bearer token, and operation schemas live in `xmq.wsdl`
(`GetClientSessions`, `CountState`, `UserControl`, ...). It is usable by tools and already
backs the UI and CLI, and its served OpenAPI document (`GET /api`) describes the implemented
operations, their authentication and their HTTP statuses. It is still neither REST nor
described by a resource-oriented facade, and it lacks many operations named in items 2, 4, 5.

**Why it matters:** automation with standard tooling and generated clients; the REST API
document is how HiveMQ customers integrate management into pipelines. The missing
*operations* matter more than the URL style, so this item follows the operation work in
items 2, 4 and 5.

**Where it lands:**

- an OpenAPI 3.0 document for the control surface, built from the implementation and
  checked by a test that fails if an implemented operation is missing from the spec, so the
  spec and the service cannot drift apart; the existing RPC paths are documented (no
  resource-oriented facade was added).
- token lifetime and refresh, scoped tokens per permission (item 6), TLS listener policy
  (already available in `web_service`), optional bind address separation.
- audit coverage of API operations (item 1).

**Sizing:** 2–3 unknowns to document and validate the existing RPC; 4–5 if a new REST facade
is built. Medium.

**Done when:** the OpenAPI document validates and a generated or hand-written client can list
clients, get client detail, disconnect/delete a client (item 2) and read and update
configuration; when items 4 and 5 are present, the document also covers backup and trace
operations; a request without a token returns 401, one lacking a permission returns 403 with
a reason, and every state-changing call produces an audit record; the test fails if a route
exists without a spec entry. The document was delivered for the 37 implemented operations;
the 401/403 statuses, the shared `Error` schema and the drift test landed with the OpenAPI
work.

---

### Tier 2 — data quality and industrial IoT

---

#### 8. Data Hub capabilities: managed schemas, data policies, behaviour policies, transformations

**HiveMQ:** HiveMQ Data Hub is a policy engine over the MQTT topic tree:
- **Schemas**: JSON Schema and Protobuf, versions, managed in Control Center and REST API.
- **Data policies**: match topic trees; validate payloads with one or more schemas; on
  failure run a pipeline of functions (`System.log`, `Metrics.Counter.increment`,
  `Mqtt.UserProperties.add`, `Delivery.redirectTo`, `Mqtt.drop`, `Mqtt.disconnect`, serdes);
  can route valid/invalid messages to different topics.
- **Behaviour policies**: predefined models (`Mqtt.events`, `Publish.duplicate`,
  `Publish.quota`) detect client behaviour and act on it.
- **Transformation scripts**: sandboxed JavaScript functions that transform payloads.
- **Modules**: packaged processing such as the `hivemq-sparkplug` module (validation,
  Protobuf→JSON, metric fan-out).
- Free mode limits this to one policy and one schema and a subset of functions; the full set
  requires a Data Hub licence.

**XMQ today:** two separate pieces, neither is a broker policy engine:
- ingress schema validation: `xmq_publish_schemas.json` beside the broker configuration maps
  topic filters to JSON Schema Draft 2020-12 files; loaded at start (restart to change);
  rejected MQTT 5 QoS 1/2 publish gets `Payload format invalid`; QoS 0 has no feedback
  (`server/PublishSchemaPolicies.cpp`, `doc/DataIntegration.md`). No Protobuf, no management
  interface, no per-policy action other than reject, no metrics per policy.
- export rules: `message_export`/`log_export` with SQL `SELECT`/`WHERE` rules, HTTP/DB/Kafka
  sinks, export-side JSON Schema validation and dead-letter topic. This filters and shapes
  data leaving the broker, not what clients receive.

No behaviour models, no duplicate/quota policy actions, no scripting, no modules.

**Why it matters:** data quality enforcement before fan-out is HiveMQ's strongest
industrial-IoT differentiator; it saves every downstream consumer from validating the same
bad device data.

**Where it lands (slices, do not start with the scripting engine):**

- 8a. **Managed validation policies**: move ingress schema config from a file into the
  shared store, expose read/create/update/delete through the Control API and UI, support
  JSON Schema first (Protobuf is item 15), add per-policy
  counters and a redirect/drop action. `server/PublishSchemaPolicies.cpp`,
  `server/ControlService.cpp`, `xmq.wsdl`, `DataIntegrationsScreen`/new Policies screen,
  cluster distribution.
- 8b. **Behaviour policies**, deliberately in three parts:
  - **8b1 — duplicate detection, counters and actions.** Detect and count duplicate
    publishes (`ClientSession::isRetransmittedPublish` already identifies the event via the
    DUP flag and the QoS 2 unreleased-id set); actions: drop (ack without delivery, as the
    duplicate refusal already does), log and per-policy counter increment. Settings: a
    configuration section, not the shared store. Where: `ClientSession` publish path,
    `server/PublishSchemaPolicies.cpp`-style stats carrier, `SystemStatistics`.
  - **8b2 — per-client publish rate / quota.** A token-bucket limit per client (and later per
    topic), actions disconnect/drop/log/metric. Needs decisions about cluster scope (a node
    limit vs a cluster-wide one) and bridge/cluster-session exemption, plus its own spike on
    the shape of the limit. Separate from 8b1 so the duplicate path stays a small hot-path
    change.
  - **8b3 — managed, persistent, cluster-consistent behaviour policies.** The 8a pattern
    applied: shared store (`xmq_behaviour_policy`), `BehaviourPolicyControl`, Ingress/Policies
    screen, audit, cluster-wide consistency. Deliberately after 8b1/8b2: it is the mechanism
    that carries their settings, not the content.
- 8c. **Transformations**: requires an embedded sandboxed script runtime (e.g. QuickJS or
  Lua) with CPU/memory/time limits — a new native dependency and a security review. Do a
  spike first; do not size until the runtime choice and its sandbox are evaluated. Export-side
  SQL transformations already cover outbound shaping.
- 8d. **Sparkplug module** is item 9; generic module packaging is out of initial scope.

**Sizing:** 8a: 3–4 unknowns; 8b1: 1–2 unknowns; 8b2: 2–3 unknowns; 8b3: 3–4 unknowns (mostly a
reproduction of the 8a mechanism); 8c: unbounded until spike. Large as a whole.

**Done when:** (8a) a policy created through the UI/API without a broker restart rejects an
invalid publish on its topic with the documented MQTT 5 reason code (or redirects it to the
configured topic), counts the rejection, and is consistent on all cluster nodes; (8b1) a
duplicate publish (DUP flag for QoS 1, unreleased id for QoS 2) is dropped or logged as
configured and the broker-level duplicate counter increments; (8b2) a client that exceeds
its publish-rate limit is dropped or disconnected as configured and the rate-limit counter
increments; (8b3) policies created through the UI/API without a restart are consistent on
all cluster nodes; existing `xmq_publish_schemas.json` configuration keeps working or has a
documented import path.

**Delivered (2026-12-29, on the 1.2.4 tree), item 8b3:** both 8b1 and 8b2 policies are now managed in the shared configuration database instead of `server_limits` alone. Table `xmq_behaviour_policy` (`server/Settings/BehaviourPolicyStore.{h,cpp}`), at most one enabled row per kind, with `kind` (`duplicate` or `publish_rate`), `action` (`allow|log|silent` for duplicate, `log|silent|disconnect` for publish_rate), `limit_per_second` (publish_rate only, 1..2147483647) and `enabled`. The publish path reads an immutable snapshot rebuilt by `Server::reloadBehaviourPolicies()` - from the store when one exists and is healthy, from `server_limits` otherwise - at start and after a management action without a restart. No store or no enabled row of a kind falls back to that kind's `server_limits`; a duplicate enabled row of a kind overrides the whole kind's `server_limits`; a disabled or unreadable store degrades to the `server_limits` values with a warning naming the error. `BehaviourPolicyControl` (list/get/create/update/delete/set_enabled, `edit_config`, audited) exposes the rows over the Control API; a node-local live count of what the policy has triggered (duplicate counters or rate-limit counters since the broker started) is reported per row. Cluster-wide consistency follows the 8a mechanism: a `BehaviourPoliciesChanged` cluster message (`$CLUSTER/request/behaviour_policies_changed`) invites every node to re-read the shared store. The web interface gained a Behaviour Policies screen under Configuration beside Ingress Policies; `server_limits.duplicate_action` and `publish_rate_*` are documented as the fallback for that kind. Protobuf is item 15; 8b1/8b2/8b3 and 8c are delivered, 8d is delivered in item 9.

**Delivered (2026-12-28, on the 1.2.4 tree), item 8b2:** a per-client publish rate limit, node-local, per client session: `server_limits.publish_rate_limit` (publishes per second, token bucket with capacity equal to the rate, default 0 = off) and `server_limits.publish_rate_action` (`log` = refuse + one line, `silent` = refuse, `disconnect` = send DISCONNECT with the quota-exceeded reason on MQTT 5, close the connection and the session, and publish the last will). Every refused publish increments `$SYS/broker/messages/publish/rate_limited`, the `publish_rate_limited` field on `BrokerMetrics`, the Prometheus and OTLP `xmq_broker_publish_rate_limited_total` counter and the statistics report line. Cluster links and bridge sessions are exempt, as they are for the other client publish policies; the limit is not cluster-wide - that is 8b3. The bucket is per-session and resets on CONNECT: a long-lived session keeps its own bucket, and nothing is shared across nodes.

**Delivered (2026-12-28, on the 1.2.4 tree), item 8b1:** the broker counts every duplicate publish it detects - a QoS 1 retransmission by the DUP flag and a QoS 2 replay by an unreleased packet id - in `$SYS/broker/messages/publish/duplicates`, the `publish_duplicate` field on `BrokerMetrics`, the Prometheus and OTLP `xmq_broker_publish_duplicate_total` counter and the statistics report line; detection is independent of the refusal, so a duplicate accepted under `allow_duplicate_messages` is counted too. `server_limits.duplicate_action` (`log`, the default, writes one line per refused duplicate at Info level; `silent` keeps no line) rides `protocol_policy_json` and is selectable in the Server Limits screen; the refusal itself is unchanged by the action. `DuplicateMessageControlTests` covers it. Per-policy duplicate counters and per-topic windows are not part of 8b1.

**Delivered (2026-12-28, on the 1.2.4 tree), item 8a:** the managed ingress policy set lives in the
shared configuration database (`server/Settings/SchemaPolicyStore.{h,cpp}`, table
`xmq_schema_policy`), cluster-wide and consistent on all nodes; the publish path reloads it at
start and after a management action without a restart. Policies carry a name, topic filter,
JSON Schema and an action (`reject` → `Payload format invalid` reason, `redirect` →
re-published to the configured topic through the internal delivery path with optional
newline-separated `key=value` user properties added to the redirected message, `drop` →
acknowledged but delivered nowhere, or `disconnect` → the publisher's connection is closed,
MQTT 5 DISCONNECT `Payload format invalid`, and its last will published); per-policy
evaluated/rejected/redirected/dropped/disconnected counters appear on the Ingress Policies
screen and through `SchemaPolicyControl` (list/get/create/update/delete/set_enabled,
`edit_config` permission, audited). The file-based `xmq_publish_schemas.json` is not
consulted once the store is present and healthy. Since Protobuf is deliberately not part of 8a (it is item 15), 8a, 8b, 8c and 8d (Sparkplug module, item 9) are all delivered.

**Delivered (2026-12-29, on the 1.2.4 tree), item 8c:** payload transformations are a managed, cluster-wide policy (table `xmq_transformation_policy` in `server/Settings/TransformationPolicyStore.{h,cpp}`): name, enabled, topic filter and an ECMAScript (ES5.1 with Duktape's partial ES2015 extensions) function body with parameters `payload` and `topic` returning the new payload string. Scripts run in the vendored Duktape 2.7 runtime wrapped by SPTK's `sptk::JavaScriptEngine` (`sptk5/JavaScript.h`, `duktape/` in SPTK): 2 MiB heap, 100 ms wall-clock timeout per call, 64 KiB script size, no filesystem/network/process/timers, `Duktape` hidden; the broker compiles the function when the policy is saved and refuses what does not compile. Matching policies run in creation order before delivery; a failure (script error, timeout or memory) refuses the publish with the MQTT 5 Implementation specific error reason and increments the rule's `failed` counter. `TransformationPolicyControl` (list/get/create/update/delete/set_enabled, `edit_config`, audited) and the Transformation Policies screen manage the set; mutations reload the node and broadcast `TransformationPoliciesChanged` (`$CLUSTER/request/transformation_policies_changed`) so every node re-reads the shared table. Protobuf is item 15; 8d (Sparkplug module) is delivered in item 9.


---

#### 9. Sparkplug Aware broker and Sparkplug processing

**HiveMQ:** Sparkplug Aware Extension (separate Apache-2.0 extension) fulfils the optional
Sparkplug 3.0 broker requirements: stores NBIRTH and DBIRTH messages as they pass, republishes
them retained under `$sparkplug/certificates/<namespace>/<group_id>/NBIRTH/<edge_node_id>`
(or the DBIRTH path), and may replace the NDEATH timestamp with delivery UTC time; optional
JSON payload logging. Data Hub's `hivemq-sparkplug` module does SparkplugB validation,
Protobuf→JSON conversion, metric fan-out to per-metric topics and an invalid-message counter.

**XMQ today:** no Sparkplug-specific code (`grep -ri sparkplug` finds none in `server/`,
`base/`, `client/`, `extension/`). Regular MQTT traffic from a Sparkplug device works on any
compliant broker (retained messages, wildcards, `$` topics), but the optional Aware Broker
behaviour and module processing are absent.

**Why it matters:** only if industrial/IIoT/UNS is a target segment; it is a prerequisite for
Sparkplug 3.0 compliance claims.

**Where it lands:**

- Aware-broker behaviour: message tap on `spBv1.0/+/+/NBIRTH/+` and `.../DBIRTH/+`; local
  retained publication to the `$sparkplug/certificates/...` topic with loop avoidance;
  optional NDEATH timestamp rewrite; settings and UI; could be implemented as an extension
  using existing tap/local publish, but publishing as the broker needs a privileged path.
- Sparkplug module (validation/Protobuf/fan-out) depends on item 8a (policy engine) and
  Protobuf support.

**Sizing:** Aware broker: 2–3 unknowns; module: depends on 8a and Protobuf (add 2–3).

**Done when:** an NBIRTH published by an edge node appears retained on the certificate topic
and a late subscriber receives it; DBIRTH follows the per-device path; an NDEATH timestamp is
rewritten when configured; an invalid SparkplugB payload increments the configured metric and
is handled per policy.

**Delivered (2026-12-29, on the 1.2.4 tree), item 9 (Aware broker + SparkplugB module):** the `sparkplug`
settings section (`enabled`, `namespace` default `spBv1.0`, `rewrite_ndeath_timestamp`),
`SparkplugControl` (`get`/`set`, `edit_config`, audited) and a Configuration → Sparkplug screen
enable the optional Sparkplug 3.0 Aware broker behaviour: NBIRTH and DBIRTH publishes are
republished retained under `$sparkplug/certificates/...` through the internal server domain,
so the certificate copy does not re-enter validation/transformations and cannot loop, and a
late subscriber receives it; NDEATH payload top-level field 1 (timestamp varint) is rewritten
to the UTC delivery time when configured, preserving every other field; `$sparkplug/...` is a
system topic. `SparkplugAwareTests` cover classification, wire rewrite and live retained
certificates plus NDEATH rewrite. The SparkplugB module (item 8d) is delivered in the same
tree: the fixed SparkplugB `Payload`/`Metric` protobuf wire format is decoded by an in-tree
parser (`server/SparkplugPayload.{h,cpp}`, no external protobuf dependency); `validate_payloads`
checks datatypes/values and requires a numeric `bdSeq` in NBIRTH/NDEATH, `invalid_action`
(`log` default, `reject` with MQTT 5 Payload format invalid, `drop`), invalid payloads increment
`$SYS/broker/sparkplug/invalid_payloads` and `xmq_broker_sparkplug_invalid_payloads_total`;
`publish_json` publishes JSON copies on `$sparkplug/json/<topic>` and `fanout_metrics` publishes
named scalar metrics on `$sparkplug/metrics/<group>/<edge>[/<device>]/<metric>`. Generic
`.proto` schema validation for ingress policies remains item 15.

---

#### 10. MQTT add-ons: analytical topics, client lifecycle topic, declared shared subscriptions

**HiveMQ:** MQTT add-ons (Enterprise/Platform) publish broker-side events as ordinary MQTT:
- `$expired`: messages removed because their expiry elapsed, with user properties (client id,
  topic, QoS, etc.) and metrics.
- `$dropped`: messages dropped instead of delivered, with reason (client queue full, shared
  subscription queue full, QoS 0 memory exceeded, write not possible, packet too large, policy
  prevented, internal), user properties and metrics.
- `$dead`: dead messages (unrouteable/undeliverable) with user properties.
- Client Lifecycle Topic (4.56+, client groups in 4.58): publishes client connect/disconnect
  events over MQTT with client id, reason and group filtering.
- Declared shared subscriptions: shared subscriptions configured on the broker so messages
  are matched and queued before any member subscribes (useful with bridges and offline queues).

**XMQ today:** `$SYS` carries aggregate counters including one dropped-publish counter; the
export path has its own `dead_letter_topic` (local QoS 0, for sink failures). No per-message
expired/dropped/dead analytical topics, no client lifecycle events, no declared shared
subscriptions.

**Why it matters:** drop/expiry events are how operators and integrations see data loss
per client/topic without parsing logs; declared subscriptions make pre-subscription queueing
and bridge topologies behave deterministically.

**Where it lands:**

- session expiry/drop sites (`ClientSession`, message queue delivery, retained expiry,
  queue limits) already distinguish reasons; emit a message on the analytical topic with
  properties (and metric increments); settings + UI; ACL/protection for the system topic.
- lifecycle events at CONNECT/disconnect/takeover; client group declaration follows item 6's
  group model or configuration.
- declared shared subscriptions: configuration object, subscription store entries created
  without a client session, queueing/expiry rules per MQTT, cluster distribution; careful
  with session-less delivery semantics (HiveMQ documents them as broker-declared
  subscriptions, not clients).

**Sizing:** 3–4 unknowns (enumerating every drop site is the bulk; user-property schema and
ACL; declared shared-subscription lifecycle).

**Done when:** overflowing a persistent session's queue produces a `$dropped` message
naming client id, topic, QoS and reason; an expiring queued message produces `$expired`;
connecting and disconnecting a client produces lifecycle events (with groups where
configured); a declared shared subscription queues a matching message before any member
connects and delivers it to the first member that subscribes, surviving restart as
configured.

**Delivered (2027-01-01, on the 1.2.5 tree), item 10 (MQTT add-ons):** the local
`mqtt_addons` settings section, `MqttAddonsControl` (`get`/`set`, `edit_config`, audited as
`mqtt_addons.set`) and Configuration → MQTT Add-ons screen manage three add-ons, all off by
default. Analytical topics (`expired_enabled`, `dropped_enabled`, `dead_enabled`) republish
the original payload and user properties non-retained on `$expired/<topic>`,
`$dropped/<topic>` and `$dead/<topic>` with `hmq-exp-*`, `hmq-drop-*` and `hmq-dead-*` user
properties naming client id, topic, QoS and origin/reason; drop sites cover session queue
limits, broker memory limit, QoS 0 offline drops, shared and declared subscription queue
limits, schema/Sparkplug policy drops and packet-too-large, expiry covers persistent-session
and declared-subscription queues, and dead detection covers publications with no matching
recipient. Client lifecycle (`client_lifecycle_enabled`) publishes QoS 1 non-retained JSON
CONNECT/DISCONNECT events on `$client-events/<group>/<identifier-type>/<identifier-value>`
with groups `all`, `remaining` and named regex groups from `client_groups`
(`name=client-id|username:pattern[,pattern...]`), `lifecycle_identifier` selection, CONNECT
user properties and disconnect initiator/reason/time. Declared shared subscriptions
(`declared_shared_subscriptions`: `$share/<group>/<filter> [qos=...] [expiry=...]
[max_messages=...]`) create a synthetic member that matches and queues messages before any
real member subscribes, persists queued messages (`RecordKind::SessionMessage`) and restores
them after restart, drains queued messages to the first real member after SUBACK, and prefers
real/cluster members thereafter. `$expired`, `$dropped`, `$dead` and `$client-events` are
top-level system namespaces, broker-only and excluded from leading wildcards.
`MqttAddonsTests` and `MqttAddonsParsingTests` cover configuration parsing/validation,
`$dropped`/`$expired`/`$dead`, lifecycle groups and declared-subscription queueing plus
restart persistence; the manual page and CHANGELOG are updated.

---

### Tier 3 — cluster and security hardening

---

#### 11. Rolling upgrades and mixed-version cluster

**HiveMQ:** documented rolling upgrades; a cluster node can be upgraded and rejoined while
the rest serve; Platform Operator performs rolling updates; persistent data is replicated and
the compatibility window is part of the product's upgrade policy.

**XMQ today:** cluster join checks require matching XMQ versions; cluster links refuse
different versions. `CHANGELOG.md` 1.2.4 states that changing the operator `spec.version`
scales the StatefulSet to 0, waits for the old pods to go, then applies the new image —
downtime for any version change; same-version restarts are ordinary rolling updates. There
is no N/N+1 protocol compatibility layer.

**Why it matters:** multi-node production clusters need upgrades without a service window;
this is the largest availability gap for an XMQ cluster.

**Where it lands:**

- define the compatibility contract first (which cluster messages and storage records must
  be backward/forward compatible for one minor version: joins, subscription updates, routed
  publications, session ownership/migration, retained revisions, coordinator state, terminal
  format). Write a short design note and test matrix before code.
- widen the version check in the join/link handshake to an accepted range; make cluster
  messages tolerant of unknown fields; version storage records if needed.
- operator: replace scale-to-0 with ordered pod replacement gated on `Ready` and the
  compatibility window; test upgrade and rollback.
- add a cluster chaos-upgrade test to `LoadTest/Cluster` and unit coverage.

**Sizing:** unbounded until the cluster wire protocol is read; expect large (spike first:
enumerate messages and schema-evolution points). Do not commit a release date before the
spike.

**Done when:** a three-node V cluster upgrades one node at a time to V+1; the new node joins,
learns subscriptions and serves clients; clients reconnect to upgraded or old nodes without
loss beyond normal takeover; the full cluster reaches V+1 with no planned downtime; the
operator performs the upgrade without scaling to 0; rollback to V works within the declared
window; a test asserts mixed-version subscription routing and session migration.

**Delivered (2027-01-01, on the 1.2.5 tree), item 11 (rolling upgrades and mixed-version clusters):**
The compatibility contract and test matrix are in `doc/RollingUpgrades.md`: same major version and
at most one minor version apart (all `1.2.x` releases are mutually compatible), with cluster
envelope v1, JSON control messages, shared session/retained records and coordinator keys frozen for
the window. `server/Cluster/VersionCompatibility.{h,cpp}` implements version parsing and the
window; cluster attach, link discovery and remote node actions (`acceptSharedJoin`,
`sendNodeAction`, `connectNode`, `onAttachNodeRequest`, `keepLinks`) check it instead of requiring
equality, and the advertised version is stored in the shared registry (`cluster:node:<guid>`
`xmq_version`) so re-linked peers are checked too; incompatible peers are refused with a
diagnostic naming both versions. `XMQ_ClusterTests` covers mixed-version subscription routing and
session migration (`mixedVersionNodesRouteSubscriptionsAndMoveSessions`), and
`LoadTest/Cluster/rolling-upgrade.json` plus `test_cluster.sh upgrade` exercise upgrading and
rolling back three nodes one at a time. The operator now uses the StatefulSet `OrderedReady`
`RollingUpdate` path for compatible `spec.version` changes and rollbacks (one pod at a time, gated
on Ready, no scale to 0), retaining the safe full-stop path only for jumps outside the window or
unknown applied versions; operator tests cover the rolling upgrade and rollback. Also updated:
`CHANGELOG.md`, `operator/README.md`, `doc/Kubernetes/OperatorPilot-*.md` and
`LoadTest/Cluster/README.md`.

---

#### 12. MQTT 5 enhanced authentication and token lifecycle

**HiveMQ:** extension SDK has both `SimpleAuthenticator` and `EnhancedAuthenticator`;
enhanced authentication uses MQTT 5 `AUTH` packets (Continue authentication and
Re-authenticate) for challenge/response and re-authentication on a live connection; used by
OAuth/JWT/OIDC and custom schemes.

**XMQ today:** CONNECT authentication is single-shot (username/password, certificate, PSK,
or an extension's decision); no `AUTH` packet state machine and no re-authentication path in
`base`/`server` or the extension ABI (only MQTT 5 `AuthenticationMethod`/`AuthenticationData`
properties are parsed as properties). The `jwt` extension verifies tokens locally but has no
introspection or revocation-list check; a cached allow can admit an expired/revoked token
until its TTL, and already-connected clients are not disconnected when the token expires
(`extension/jwt/README.md`).

**Why it matters:** challenge/response authentication without sending a reusable secret in
CONNECT; credential rotation/revocation during a long-lived session; parity with the MQTT 5
authentication mechanism HiveMQ extensions can use.

**Where it lands:**

- `base` packet codec for AUTH; `ClientSession` CONNECT state machine (CONNACK vs AUTH
  exchange, reason codes 0x18/0x19, disconnect handling); extension ABI capability for
  enhanced authenticators (new capability flag, not a break of existing ABI).
- token lifecycle: optional introspection endpoint and deny-list/recheck policy for `jwt`;
  periodic revalidation and disconnect on expiry/revocation when enabled; document the cost.

**Sizing:** AUTH across broker/ABI: 3–4 unknowns (protocol state machine, extension
handshake, timeouts); token lifecycle: 2–3 unknowns.

**Done when:** a client configured for an enhanced authenticator can complete a
challenge/response with `AUTH` packets and connect, and fail with a documented reason code
when it does not; re-authentication on a live connection succeeds or disconnects per the
extension decision; with token recheck enabled a revoked/expired token causes the connected
client to be disconnected and the next CONNECT to fail.

**Delivered (2027-01-01, on the 1.2.5 tree), item 12 (MQTT 5 enhanced authentication and token lifecycle):** the `base` codec now carries the MQTT 5 `AUTH` packet — frame type 0xF0, `common/AuthMessage.h`, parsed and serialized by `common/mqtt/MessageReader.cpp` and `common/mqtt/MessageWriter.cpp` for MQTT 5 only — with reason codes `ContinueAuthentication` (0x18) and `ReAuthenticate` (0x19) in `base/ReasonCode.h`. The extension ABI is extended additively with `XMQ_CAP_ENHANCED_AUTHENTICATOR` and the `xmq_enhanced_authenticator` step interface (`extension/xmq_extension.h`), so `Server::runEnhancedAuthStep` and `ClientSession::handleAuthPacket` run a challenge/response between CONNECT and CONNACK and re-authentication on a live connection; a refused re-authentication disconnects with `AuthenticationFailed` (0x86) and publishes the last will, and a CONNECT naming an `AuthenticationMethod` that no enhanced authenticator handles is refused with `BadAuthenticationMethod` (0x8C). The second additive capability, `XMQ_CAP_PERIODIC_RECHECK` with `xmq_recheck_authenticator`, lets `xmq_jwt` re-verify a connected client's token every `recheck_seconds` and disconnect it, with last will, when it no longer verifies, refusing the next CONNECT; the optional `deny_list_file` and `introspection_url` (RFC 7662, optional Basic credentials) hooks bypass the decision cache and fail closed when unavailable. AUTH, re-authentication and re-check decisions are written to the audit log (`auth.enhanced`, `auth.reauth`, `auth.recheck`) when audit is enabled, and `--check-config` validates `recheck_seconds` for any extension. `demo/auth/` adds the `libxmq_demo_auth` extension (SCRAM-SHA-256 and HMAC-SHA256) and the `xmq_demo_auth` CLI. Coverage: `AuthMessageTests` (round-trip and reason codes), `Connection_AuthChallenge` (challenge/response completes, wrong answer refused, re-authentication succeeds and is denied, unknown method refused), `Connection_Recheck` (expired token disconnects with will and refuses the next CONNECT) and `extension/jwt/tests/JwtTests` (recheck bounds, deny-list, introspection).

---

#### 13. Certificate revocation automation (OCSP, CRL refresh)

**HiveMQ:** CRL and OCSP checks for client certificates, including OCSP stapling by the
broker (fetches and caches the responder's status and staples it into the server handshake).

**XMQ today:** `ssl_keys.crlfile` and `identity_field` are enforced at CONNECT
(`server/CertificateIdentity.cpp`), but `doc/CertificateIdentity.md` states the broker neither
downloads CRL distribution points nor contacts an OCSP responder; an empty `crlfile` means no
revocation check, not a fallback. Bridge client TLS supports requiring a stapled OCSP
response from a remote (`bridge_require_ocsp` in `CHANGELOG.md` 1.2.3), which is the client
side only. No OCSP stapling on listeners.

**Why it matters:** revoked device certificates must stop working without hand-edited files
and restarts; stapling is expected in regulated TLS deployments.

**Where it lands:**

- listener TLS: enable OCSP stapling in the server SSL context and a fetch/cache timer;
  per-connection OCSP check for client certificates with cache and failure policy; CRL fetch
  from distribution points on a timer and atomic swap; expose fields in `SSLKeys`/listener
  settings and UI; never fail open silently.
- tests with a local OCSP responder (extension tests already provision OpenSSL fixtures).

**Sizing:** 3–4 unknowns (SPTK `SSLContext` capabilities for stapling and OCSP callbacks;
cache/failure semantics; per-listener configuration).

**Done when:** `openssl s_client -status` against a configured listener shows a stapled OCSP
response; a revoked client certificate is refused at CONNECT; a CRL fetched from the
configured distribution point replaces the old one without restart and a newly revoked
certificate is refused; an unreachable responder follows the documented failure policy.

**Delivered (2027-01-02, on the 1.2.5 tree), item 13 (certificate revocation automation):** three
mechanisms under `connections.ssl_keys`, all off by default so an existing configuration behaves
as before, and all failing closed. `server/CertificateRevocation.{h,cpp}` builds and validates the
OCSP requests and responses and fetches CRLs; `server/Server.cpp` drives them. **Listener TLS
stapling:** `ssl_keys.ocsp_responder_url` names the responder the broker fetches the status of its
own certificate from; a per-listener staple cache keyed by certificate file path is fed by a
self-rescheduling `sptk::Timer` (success → full interval, failure → `min(interval, 60s)`, immediate
refresh from `setSSLKeys()`) and applied through the SPTK `configureServerTlsHandshake` hook, so
`openssl s_client -status` shows a response. A staple that cannot be fetched, parsed, signature-
checked or validity-checked degrades to stapling nothing, never to refusing connections - stapling
is an optimisation. **Per-connection client OCSP check:** `ssl_keys.ocsp_url` is the responder a
connecting client's certificate is asked of at MQTT CONNECT, on the `verifyCertificateIdentity`
completion path; the configured responder is always the one asked (the broker does not read AIA or
CRL distribution points embedded in certificates); only GOOD and REVOKED statuses are cached (keyed
by certificate and responder URL) and an UNKNOWN status is never cached as a pass. A revoked, unknown or
undeterminable status refuses the CONNECT with `AuthenticationFailed` (MQTT 5) / error 3 (3.1.1)
via `m_extensions.publishError(LogSubject::Connect, "certificate_refused", ...)`, and so does an
unreachable or invalid responder - there is no fail-open mode. **Automatic CRL fetch:**
`ssl_keys.crl_url` (a URL or file path) is fetched on the same timer and passed into
`verifyCertificateIdentity` as an additional in-memory PEM source beside the configured `crlfile`;
a missing or expired fetched list refuses the CONNECT. `ssl_keys.ocsp_refresh_seconds` (default
3600) sets the refresh interval. Each mechanism can be overridden on one encrypted listener with the
per-listener `ocsp_responder_url`, `ocsp_url` and `crl_url` fields on `Listener`
(`server/Settings/ListenerManager.cpp` validates them; an empty or absent value falls back to the
global `ssl_keys` value), and `Settings --check-config` validates the set-path values. The SSL Keys
screen (`gui-react/src/screen/SSLKeysScreen.jsx`), the Listeners manual page and
`doc/CertificateIdentity.md` describe the fields. Coverage: `test/ServerTests/CertificateRevocationTests.cpp`
generates an isolated CA, certificates and an in-process OCSP responder and CRL server, and covers
stapling on a configured listener, a revoked client certificate refused at CONNECT, a CRL fetched
from its distribution point replacing the old list without a restart, and an unreachable responder
refusing the connection. The stapling hook is the minimal SPTK change on `task/ocsp-stapling`
(SPTK 5.6.27).

---

### Tier 4 — demand-driven connector parity

---

#### 14. Connectors that remain beyond the generic sinks

**HiveMQ Enterprise Extensions:** Kafka, Amazon Kinesis, Google Cloud Pub/Sub, Microsoft SQL
Server, MongoDB, MySQL, PostgreSQL, Snowflake, Data Lake (Amazon S3 and Azure Blob Storage,
Parquet rows), Distributed Tracing, Bridge. Kafka and SQL databases already have XMQ
equivalents; the Bridge exists on XMQ.

**XMQ today:** `http_sink`, `db_sink` (PostgreSQL, MySQL, Oracle, SQLite, MSSQL),
`kafka_sink` and `kafka_source`; persistent queue, dead-letter, SQL rules. No Kinesis or
Pub/Sub, no MongoDB/Snowflake-specific sink, no S3/Azure Blob Parquet sink, no OpenTelemetry
trace export. `doc/Tasks-1.2.1.md` already plans an InfluxDB sink and an S3-compatible object
storage sink (`object_storage_sink`), and records that the larger connector catalogue and
warehouse-specific integrations were deliberately out of scope for the ordinary small-user
focus.

**Why it matters:** only where a specific target system is a requirement; the generic sinks
already avoid custom middleware for most deployments.

**Where it lands / decision:**

- finish the already-planned `object_storage_sink` (it covers the S3-compatible archival use
  case; Parquet output is a further step) and the InfluxDB sink; treat those as the existing
  1.2.1 tasks, not a new plan.
- Kinesis/Pub/Sub/MongoDB/Snowflake: do not implement speculatively; add an extension each
  when a deployment requires it, following the `extension/webhook` sink architecture.
- Distributed tracing: OpenTelemetry spans across the broker and extensions is a separate
  design; metrics/logs OTLP export is in item 3 and does not imply traces.

**Sizing:** per target 2–4 unknowns; the sink framework means no new architecture.

**Done when:** for a chosen target, an exporter posts to a local emulator/real service with
TLS and credentials, retries through the persistent queue, sends permanent failures to the
dead-letter topic, and is documented and tested (same acceptance shape as the existing
HTTP/DB/Kafka sinks).

---

#### 15. Protobuf schema validation for ingress policies

**HiveMQ:** Data Hub schemas support JSON Schema and Protobuf; a managed policy validates
payloads against either before delivery.

**XMQ today:** managed ingress policies (item 8a) validate JSON Schema only, through the
header-only jsoncons vendored in SPTK. Protobuf support was deliberately moved out of 8a
to keep 8a free of new native dependencies; it is this separate item.

**Why it matters:** Protobuf-based devices (and the Sparkplug module, item 9, which
decodes SparkplugB payloads) need payload validation before fan-out; without it the data
quality story covers only JSON devices.

**Where it lands:**

- a pure C++ Protobuf schema validator built with SPTK, with no external protobuf runtime,
  `libprotoc` or `protoc`: a `.proto` text parser for the proto2/proto3 subset needed
  (messages, scalar fields, nested messages/enums, repeated/packed, maps, oneof, imports
  and well-known types) plus a wire-format validator, vendored like jsoncons/sqlite3 or
  written in-house.
- do not add Google protobuf as a build or runtime dependency: it needs a native library
  and DLL/SO per platform (Windows MSI, BSD ports, Linux sonames), and compiling managed
  `.proto` text at runtime would also need `libprotoc`/`protoc` on the broker host. A
  CMake option that can be off on some nodes is not acceptable either, because the policy
  store is cluster-wide and every node must enforce the same policy.
- `SchemaPolicyStore`/`xmq_schema_policy` gains a schema type (`json_schema` |
  `protobuf`); `SchemaPolicyControl` and the Ingress Policies screen let the operator
  choose it and validate the schema at save; `PublishSchemaPolicies` validates Protobuf
  payloads on the existing reject/redirect path and keeps the per-policy counters.
- tests for the parser and validator (valid/invalid payloads, nested/map/repeated/oneof,
  required fields, well-known types), the Control API/UI round-trip and the publish path.

**Sizing:** 3–5 unknowns (coverage of the `.proto` parser and wire validator, well-known
types, cost of validation without a compiled schema object); unbounded only if the Google
protobuf runtime path is taken instead.

**Done when:** a policy with a Protobuf schema created through the UI/API without a
restart rejects an invalid payload on its topic with the documented MQTT 5 reason code and
accepts a valid one; per-policy counters increment; the policy is consistent on all
cluster nodes; `./test/xmq_unit_tests` passes; and the build pulls in no new native
library on Linux, BSD or Windows compared with 1.2.4. The Sparkplug module (item 9)
reuses the same parser.

---

## Suggested work order

Do not read the tier order as a strict sequence; these are the dependencies:

1. **Audit (1)** first: small, and items 2, 4, 5, 6 add events to it.
2. **Client administration (2)** next: immediate operational value, defines the cluster
   command-routing pattern item 4/5 can reuse.
3. **RBAC and IdP login (6)** before the REST API (7), so new API endpoints are born with
   permissions.
4. **Metrics history + alerts (3)** and **trace/archive (4)** can run in parallel; item 10's
   drop/expiry topics feed the same observability story and can start as a small item.
5. **Backup/restore (5)** is independent of UI work and large; start with the portable format
   design before writing code.
6. **Rolling upgrades (11)** is the highest-value cluster item and the least predictable:
   run the compatibility spike before committing.
7. **Data Hub slices (8a → 8b → 8c)** and **Sparkplug (9, after 8a)** are the largest
   investment; sequence them by whether industrial data quality is a product goal.
8. **Enhanced auth / token lifecycle (12)** and **OCSP/CRL (13)** are bounded protocol items.
9. **Connectors (14)** last and only on demand; the object storage sink is already tracked
   in `doc/Tasks-1.2.1.md`.
10. **Protobuf schema validation (15)** last: a pure C++ validator in SPTK with no new
    native dependency; 8a is finished without it, and Sparkplug (item 9) reuses it.

Parallelism note from project rules: only one full test/build run at a time through
`~/.local/bin/xmq-tests-locked`; do not run two farm builds at once; documentation changes go
to both `~/workspace/xmq_public` and `~/workspace/xmq_web_site` only when the item changes
manual pages (this file is an internal plan, not a manual page).

## Evidence expected per item

Each item lands with: the code and configuration change; tests covering the stated done-when
behaviour (unit where possible, integration on a two-node cluster for cluster items);
`xmq_server --check-config` accepting the new keys and refusing invalid ones; the manual/UI
text where an operator sees it; and an entry in `CHANGELOG.md` under the release it ships in.
Measurements (bench scenarios, persistence runs) are needed only where the item promises no
performance regression: item 4 (hot path tap) and item 10 (drop instrumentation) must show
the relevant scenario unchanged against the baseline, measured on the home stand and not
filed as a published set unless it is a release run.

## Verification sources (2026-12-25)

XMQ, this tree at `ee4aa63`: `VERSION.txt`, `CHANGELOG.md`, `xmq.wsdl`,
`server/ControlApiClient.cpp`, `server/PublishSchemaPolicies.cpp`,
`server/Settings/Settings.cpp`, `storage/StorageBackend.h`, `storage/SQLStorage.cpp`,
`extension/{README.md,ldap/README.md,jwt/README.md,http-auth/README.md,webhook}`,
`doc/{Prometheus.md,Cluster.md,DataIntegration.md,CertificateIdentity.md,Tasks-1.2.1.md,MosquittoGapPlan.md}`,
`operator/{README.md,chart/Chart.yaml}`,
`gui-react/src/screen/{DashboardScreen,SessionsScreen,UsersScreen}.jsx`,
`test/ServerTests/Connection_WebSocket.cpp`.

HiveMQ (public documentation and pricing page, accessed 2026-12-25):

- <https://docs.hivemq.com/hivemq/latest/user-guide/index.html> — MQTT versions and features.
- <https://docs.hivemq.com/hivemq/latest/user-guide/security.html> — audit log, TLS, OCSP.
- <https://docs.hivemq.com/hivemq/latest/user-guide/cluster.html> — cluster, replication,
  rolling upgrades, disaster recovery.
- <https://docs.hivemq.com/hivemq/latest/user-guide/backup-restore.html> — backup content,
  live restore conflict rules.
- <https://docs.hivemq.com/hivemq/latest/user-guide/monitoring.html> — metrics, Prometheus,
  JMX, InfluxDB.
- <https://docs.hivemq.com/hivemq/latest/rest-api/index.html> — REST API, OpenAPI, endpoints.
- <https://docs.hivemq.com/hivemq/latest/extensions/authentication.html> — simple and
  enhanced (MQTT 5 AUTH) authenticators.
- <https://docs.hivemq.com/hivemq/latest/data-hub/index.html> — Data Hub features, free mode
  limits.
- <https://docs.hivemq.com/hivemq/latest/enterprise-extensions/index.html> — Enterprise
  Extensions catalogue.
- <https://docs.hivemq.com/hivemq-control-center/latest/index.html> — Control Center views
  (dashboard, clients, trace recordings, diagnostic archive, Data Hub).
- <https://docs.hivemq.com/hivemq/latest/user-guide/mqtt-add-ons.html> and
  <https://docs.hivemq.com/hivemq/latest/user-guide/declared-shared-subscriptions.html> —
  analytical/lifecycle topic add-ons and declared shared subscriptions.
- <https://www.hivemq.com/products/extensions/sparkplug-aware-extension/> — Sparkplug Aware
  Extension.
- <https://www.hivemq.com/products/mqtt-broker/> and <https://www.hivemq.com/pricing/> —
  Platform messaging, feature matrix and plan differences.
