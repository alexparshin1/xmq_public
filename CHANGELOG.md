# Changelog

What changed in each release, for someone deciding whether and how to upgrade. A new section is written whenever the
version number changes.

This file starts at 0.9.14. Earlier releases are not described here; their history is in the commit log.

Announcements published on the website live in `doc/news/` and are a different thing: they are written for readers who
are not upgrading anything, and most releases do not get one.

## 1.2.5 — 2026-12-30

Requires SPTK 5.6.27.

### Added

- **MQTT add-ons (HiveMQ gap plan item 10).** New local `mqtt_addons` settings section,
  `MqttAddonsControl` (`get`/`set`, `edit_config`, audited as `mqtt_addons.set`) and a
  Configuration → MQTT Add-ons screen. All add-ons are off by default:
  - **Analytical topics:** `expired_enabled`/`dropped_enabled`/`dead_enabled` republish
    expired, dropped and undeliverable messages non-retained on `$expired/<topic>`,
    `$dropped/<topic>` and `$dead/<topic>` preserving payload and user properties, with
    `hmq-exp-*`, `hmq-drop-*` and `hmq-dead-*` user properties naming client id, topic, QoS
    and reason/origin. Drop sites include session queue limits, broker memory limit, QoS 0
    offline queueing, shared-subscription queue limits, declared-subscription overflow,
    schema/policy drops and packet-too-large; expiry emission covers persistent-session and
    declared-subscription queues; dead detection covers publications with no matching
    recipient. Analytical publications use the server domain and never re-report themselves.
  - **Client lifecycle topic:** `client_lifecycle_enabled` publishes CONNECT/DISCONNECT
    JSON events at QoS 1 on `$client-events/<group>/<identifier-type>/<identifier-value>`,
    with reserved groups `all` and `remaining` and named regex groups from `client_groups`
    (`name=client-id|username:pattern[,pattern...]`), configurable `lifecycle_identifier`,
    and percent-encoded identifiers.
  - **Declared shared subscriptions:** `declared_shared_subscriptions` lines
    `$share/<group>/<filter> [qos=0|1|2] [expiry=<seconds>] [max_messages=<n>]` create a
    synthetic shared-subscription member that matches and queues messages before any real
    member subscribes, persists queued messages under `RecordKind::SessionMessage`, restores
    them at restart, and drains them to the first real member while preferring real/cluster
    members for later messages. Queue expiry emits `$expired`; overflow emits `$dropped`.
  - `$expired`, `$dropped`, `$dead` and `$client-events` are top-level system namespaces
    (broker-only publishes, excluded from leading wildcards, subject to topic permissions).

- **Rolling upgrades and mixed-version clusters within a one-minor window.** Cluster joins, link
  handshakes and remote node actions accept versions in the compatibility window (same major and
  at most one minor apart; all `1.2.x` releases match) instead of requiring exact equality. The
  advertised node version is kept in the shared cluster registry (`cluster:node:<guid>`), and
  incompatible peers are refused with a diagnostic naming both versions. The frozen cluster
  envelope v1 and JSON control messages, shared session/retained records and coordinator state
  are the declared compatibility contract in `doc/RollingUpgrades.md`, with a test matrix. The
  Kubernetes operator now performs an ordered `RollingUpdate` (one pod at a time, gated on
  Ready) for version changes and rollbacks inside the window instead of scaling the StatefulSet
  to 0; jumps outside the window keep the safe full-stop path. `XMQ_ClusterTests` covers
  mixed-version subscription routing and session migration, and `LoadTest/Cluster/rolling-upgrade.json`
  plus `test_cluster.sh upgrade` exercise a three-node rolling upgrade and rollback.

- **MQTT 5 enhanced authentication.** `AUTH` packets (0x18 Continue authentication, 0x19
  Re-authenticate) and an additive `XMQ_CAP_ENHANCED_AUTHENTICATOR` extension ABI let a
  challenge/response authenticator run between CONNECT and CONNACK, and re-authentication on a
  live connection; a refused re-authentication disconnects with `AuthenticationFailed` and
  publishes the last will. A CONNECT naming an `AuthenticationMethod` no enhanced authenticator
  handles is refused with `Bad authentication method` (0x8C). Enhanced exchanges resolve the
  client's ACL group on the authentication thread before the will and publish checks.

- **Token lifecycle for `xmq_jwt`.** `recheck_seconds` periodically re-verifies a connected
  client's token and disconnects it (with last will) when it is no longer valid; the next CONNECT
  is refused. New optional revocation hooks: `deny_list_file` (revoked tokens, one per line, read
  on every check) and `introspection_url` (RFC 7662, optional Basic credentials). Both bypass the
  decision cache while configured and fail closed when unavailable. The broker checks
  `recheck_seconds` for any extension in `--check-config`; AUTH, re-authentication and re-check
  decisions are written to the audit log when audit is enabled.

- **Demo authentication utility (function demo).** New `demo/auth/` pair: the `libxmq_demo_auth`
  extension drives MQTT 5 `AUTH` exchanges for `SCRAM-SHA-256` and `HMAC-SHA256`, and the
  `xmq_demo_auth` CLI demonstrates both methods (including re-authentication) packet by packet.
  The broker now forwards CONNECT `AuthenticationData` to the enhanced authenticator as step one's
  method data, so a client-first SCRAM message can travel in CONNECT.

- **Automatic certificate revocation checking (HiveMQ gap plan item 13).** Three mechanisms under
  `connections.ssl_keys`, all off by default so an existing configuration behaves as before, and
  all failing closed - a revocation check that cannot be satisfied refuses the connection rather
  than letting it through:
  - **OCSP stapling:** `ocsp_responder_url` names the responder the broker fetches the status of
    its own certificate from; the validated response is stapled into every TLS handshake through
    the SPTK `configureServerTlsHandshake` hook, so `openssl s_client -status` shows a response.
    A staple that cannot be fetched or validated degrades to stapling nothing, never to refusing
    connections.
  - **Per-connection client OCSP check:** `ocsp_url` is the responder a connecting client's
    certificate is asked of at MQTT CONNECT (the configured responder is always the one asked;
    distribution points embedded in certificates are not read). A revoked, unknown or
    undeterminable status refuses the CONNECT with `AuthenticationFailed` (MQTT 5) / error 3
    (3.1.1), and so does an unreachable responder - there is no fail-open mode.
  - **Automatic CRL fetch:** `crl_url` (a URL or file path, PEM or DER) is fetched on a timer and
    checked at each CONNECT, replacing the need to upload a bundle by hand; a missing or expired
    fetched list refuses the CONNECT. `ocsp_refresh_seconds` (default 3600) sets the refresh
    interval; a failed refresh retries within a minute.
  Each can be overridden on one encrypted listener with the per-listener `ocsp_responder_url`,
  `ocsp_url` and `crl_url` fields on `Listener`; an empty or absent value falls back to the global
  `ssl_keys` value. The SSL Keys screen and the Listeners manual page describe the fields.

### Changed

- Baseline package set refreshed for 1.2.5 (`packages/baseline/*.json` and `expected-dependencies.txt`).

### Documentation

- New pages: client session actions (disconnect, delete session, manage subscriptions) and trace recordings plus the diagnostic archive, with a link between the backup and diagnostic archive pages.
- New MQTT Add-ons manual page covering analytical topics, client lifecycle events and declared shared subscriptions.

## 1.2.4 — 2026-12-30

Requires SPTK 5.6.26.

### Added

- **Managed ingress JSON Schema policies.** The ingress JSON Schema validation from
  `xmq_publish_schemas.json` is now a cluster-wide, shared-store policy set: a `xmq_schema_policy`
  table in the accounts database (SQLite beside the configuration by default) holds topic filters,
  schemas, an action (`reject`, `redirect`, `drop` or `disconnect`) and, for redirect, the target
  topic and optional user properties. The file is
  still honored when there is no database: it remains the source of truth, and an empty managed
  store imports one copy of its entries on first boot, logged once, without ever re-importing a
  steady-state reload. A redirect policy republishes a rejected publication to its configured
  topic through an internal delivery path (it never re-enters validation), can add MQTT 5 user
  properties to the redirected message, and increments a
  per-policy redirected counter; a drop policy acknowledges the publish and delivers nothing; a
  disconnect policy closes the publisher's connection (MQTT 5 `Payload format invalid`
  DISCONNECT) and publishes its last will; rejected publications keep the existing
  `Payload format invalid` reason. Per-policy evaluated/rejected/redirected/dropped/disconnected
  counters reset on reload. A `SchemaPolicyControl` control operation
  (list/get/create/update/delete/set_enabled, `edit_config` permission, audit-logged) and an
  **Ingress Policies** screen in the web interface manage the set; the file is not consulted once
  the store is present and healthy.

- **Managed behaviour policies.** The duplicate-publish handling and the per-client publish rate
  limit are now managed in the shared configuration database instead of `server_limits` alone: a
  `xmq_behaviour_policy` table (SQLite beside the configuration by default) holds a name, a kind
  (`duplicate` or `publish_rate`), an action (`allow|log|silent` for duplicate, `log|silent|disconnect`
  for publish_rate), a limit per second (publish_rate only, 1..2147483647) and an enabled flag, at most
  one enabled row per kind. The publish path reads an immutable snapshot rebuilt at start, after a
  management action and after a `BehaviourPoliciesChanged` cluster invitation; no store or no enabled
  row of a kind falls back to that kind's `server_limits`, and an enabled row of a kind overrides the
  whole kind's `server_limits`. `BehaviourPolicyControl` (list/get/create/update/delete/set_enabled,
  `edit_config` permission, audit-logged, reports the per-node live triggered count per row) and a
  **Behaviour Policies** screen under Configuration manage the set; cluster-wide consistency follows
  the shared store and the `BehaviourPoliciesChanged` cluster command. `server_limits.duplicate_action`
  and `server_limits.publish_rate_*` are documented as the per-kind fallback.

- **Managed payload transformation policies.** A new `xmq_transformation_policy` table in the
  shared configuration database holds transformations matched by topic filter; each script is the
  body of an ECMAScript (ES5.1 + Duktape extensions) function `(payload, topic)` returning the new
  payload, compiled into a sandboxed Duktape runtime vendored in SPTK (`sptk::JavaScriptEngine`,
  per-call 2 MiB heap, 100 ms timeout, 64 KiB script limit, no host functions). Matching policies
  run in creation order before delivery; a script error, timeout or memory exhaustion refuses the
  publish with the Implementation specific error reason. `TransformationPolicyControl`
  (list/get/create/update/delete/set_enabled, `edit_config`, audited) and the Transformation
  Policies screen manage them; a mutation reloads the node and broadcasts the
  `TransformationPoliciesChanged` cluster invitation so every node re-reads the shared table.
  Per-policy evaluated/transformed/failed counters are reported.

- **Sparkplug Aware broker.** A new `sparkplug` settings section (`enabled`, `namespace`
  default `spBv1.0`, `rewrite_ndeath_timestamp`), `SparkplugControl` (`get`/`set`, `edit_config`,
  audited as `sparkplug.set`) and a Configuration → Sparkplug screen enable the optional
  Sparkplug 3.0 Aware broker behaviour: NBIRTH and DBIRTH publishes are republished retained
  under `$sparkplug/certificates/<namespace>/<group>/<type>/<edge>[/<device>]` through the
  internal server domain (no loop, late subscribers receive the certificate), and NDEATH
  payload timestamp field 1 can be rewritten to the UTC delivery time with the rest of the
  protobuf wire data preserved. `$sparkplug/...` is accepted as a system topic. The SparkplugB
  module adds `validate_payloads`/`invalid_action` (`log`, `reject`, `drop`), an invalid-payload
  counter in `$SYS/broker/sparkplug/invalid_payloads` and Prometheus/OTLP
  (`xmq_broker_sparkplug_invalid_payloads_total`), `publish_json` (JSON copies on
  `$sparkplug/json/<topic>`) and `fanout_metrics` (scalar metrics on
  `$sparkplug/metrics/<group>/<edge>[/<device>]/<metric>`), decoded by an in-tree protobuf wire
  parser for the fixed SparkplugB schema (no external protobuf library).

- **Administrative RBAC and identity-provider management login.** Administrative rights are named
  permissions (`read_state`, `edit_config`, `edit_security`, `manage_users`, `manage_cluster`,
  `manage_sessions`, `manage_server`, `backup`, `manage_extensions`) assigned to groups; the
  `Administrators` group keeps all of them. Server start/stop/pause/resume and configuration or
  extension reloads are `manage_server`, separate from `edit_config`. Every control operation
  checks its permission, a refusal names the missing permission and is written to the audit log, and `Login` returns the permission set so
  the web interface hides pages and controls the account may not use and refuses direct visits
  with a clear message. Groups and their permissions are edited on the Groups page; changes are
  audited and apply to live sessions at once. The new `management_auth` configuration section
  (in the file and in the split configuration shape) authenticates the management interface with
  `local` accounts (default), `jwt`/OIDC (HS256/RS256/ES256, PEM key or JWKS, issuer/expiry/audience
  checks, configurable username and groups claims) or `ldap`/Active Directory (LDAPS or StartTLS,
  user search and mapped group membership), with claim/directory groups mapped to existing XMQ
  groups and bearer tokens issued through the existing session mechanism.

- **Audit log of administrative actions.** The control API appends one JSON object per line to an
  audit file for sign-in success and failure, account and group changes, topic permissions,
  listeners, server start/stop/reload, limits, persistence, logging, Prometheus, web interface,
  initial setup, extensions, bridges, TLS keys and pre-shared keys, imports, account exports,
  audit settings and accepted cluster actions. The new `audit` configuration section and
  `AuditControl` operation (with a Configuration → Audit page) choose `enabled` (default true),
  `path` (default `audit.log` in the logs directory) and `keep_days` (default 0, keep all).
  Records carry timestamp, node, node address, user, source channel, source address, operation,
  target, result and detail. The active file is rotated daily to a timestamped archive and restricted to its owner on
  Unix. Audit is fail-closed: an action is refused before changing configuration when the log
  cannot be opened or written, and a sign-in whose success cannot be recorded fails. The section
  stays in the configuration file when the other node settings live in a shared SQL database.

- **Client administration actions.** The control API adds `ClientControl` (and the Sessions
  page adds confirmed row actions) to disconnect a connected client with or without publishing
  its last will, delete a persistent session together with its record, queued messages and
  ownership marker, and list, add or remove a session's subscriptions. A cluster node that does
  not hold the session routes the action to the owner node over the cluster link; a stored
  session whose owner is gone is claimed and handled through the shared storage. Every action
  refuses non-administrators and is recorded in the audit log.

- **SQL persistence backends and `persistence.uri`.** The storage URI now selects the backend by
  scheme: `sqlite3://` (embedded, single file), `postgresql://` (also `postgres://`) and
  `mysql://` (also `mariadb://`), alongside `redis://` and `rediss://`. The SQL backends use one
  transactional implementation: batches are atomic, the schema is created on first connect,
  `clean_start` clears only this node's records, and `ack_after_store` uses `PRAGMA journal_mode=WAL`
  with `synchronous=FULL` on SQLite and `synchronous_commit=remote_apply` on PostgreSQL. SQL
  backends are single-node: cluster mode reports `cluster=false` and is refused. Existing
  configurations keep working: `persistence.redis_uri` and `persistence.max_redis_connections`
  remain accepted aliases for `persistence.uri` and `persistence.max_storage_connections`, while a
  configuration naming both URI keys is refused by `--check-config` and at start.

- **OpenTelemetry OTLP export.** The new `otlp` configuration section and `OtlpControl`
  operation (with a Configuration → OpenTelemetry page) push the broker's counters to an
  OpenTelemetry collector over OTLP/HTTP: the same `SystemStatistics` and host figures the
  Prometheus endpoint answers, encoded as metrics on `/v1/metrics`, and, when the log side is
  on, the broker's log lines as log records on `/v1/logs`, at or above a chosen syslog
  priority. Metrics are pushed on `interval_seconds` (5–86400, default 60; the first push comes
  one interval after start), log lines flush on their own five-second cadence from a 4096-record
  queue that drops the oldest first. Pushes carry `Content-Type: application/x-protobuf` and,
  with `username` and `password`, HTTP Basic authentication; `https://` verifies the collector's
  certificate against the system trust or the `ca_file` authority. The exporter's own failure
  lines carry an `[OTLP] ` prefix that keeps them out of the push. The password is kept as text,
  unlike the Prometheus verifier, because the collector needs it with every push; the interface
  masks it and never sends it back. The Prometheus listener is unchanged: pull stays pull.

- **Backup, deployment template and restore.** `xmq_server --backup FILE` and the
  `GetBackupArchive` control operation (**Operation → Backup and template → Make backup**) write
  one compressed ZIP with `manifest.json` format `xmq-backup` version 1: the full effective
  configuration with secrets, `xmq_node.id`, TLS/CA/CRL/PSK files and extension configuration
  files the configuration names, a logical `configuration-database.jsonl` dump of all
  configuration tables (accounts with their verifiers, groups, ACL, cluster credential, node rows,
  listeners, PSKs, extension instances and metric history), and backend-neutral
  `storage-records.jsonl` records for persistent sessions, queued messages, QoS 2 IDs, ownership,
  node links, retained and node records. The command-line file is created owner-only; the archive
  contains secrets and is not a diagnostic archive. The web interface asks for the destination
  directory on the host and the archive file name, pre-filled from `GetBackupDefaults` with
  `var/lib/xmq/backups` under the installation prefix and a generated local-time name, creates a missing directory; `GetBackupArchive` accepts the same optional `directory` and `name`
  (without a directory it still returns the ZIP as Base64). `xmq_server --template FILE` and
  `GetTemplateArchive` (**Make template**, same dialog) write a sanitized standalone deployment ZIP with a fresh
  node identity, local SQLite `xmq_users.db` carrying users/groups/ACL with empty password
  verifiers and no cluster credential or PSKs, no private keys, passwords or URI credentials,
  persistence/cluster/OTLP/Prometheus disabled and no broker records. `xmq_server --restore FILE`
  is the offline recovery command: `-c` is optional (the default configuration file is the target
  when omitted), it does not read the existing configuration, and it hard-overwrites the
  configuration, configuration database tables, node identity, TLS material and extension
  configuration. `--restore-data-mode preserve|restore|clear` (default **preserve**) leaves
  existing broker records untouched, clears and imports records and cluster Redis state from the
  archive, or removes stored records; restoring in place keeps the node's original SQLite and
  material paths, while a new target directory rewrites them beside `-c`. A PostgreSQL/MySQL
  configuration database is named by `--restore-database-uri`; a target SQL or Redis storage is
  named by `--restore-storage-uri` or kept from the backup. The control API records
  `backup.create` and `template.create` audit events (with the saved path when written to a
  directory), and the Backup and Restore page offers Backup and Restore tabs with per-action
  descriptions, refreshes generated archive names when its dialog opens, and confirms a restore
  with directory, backup file, data mode and the replacement notice before calling
  `RestoreBackup`; the dialog lists `.zip` archives in the backup directory and `RestoreBackup`
  accepts host `directory`/`name` as well as Base64 `content`. Covered by
  `BackupArchiveTests` (formats, secrets absent from templates, strict and emergency restore
  round-trips and data modes), `AuditLogTests` and React `BackupScreen` tests; a live CLI
  round-trip restored a persistent session with a queued QoS 1 message and a retained message.

- **Consistent live backup, hard-overwrite restore and cluster recovery.** Making a backup through
  the control interface pauses MQTT service while the archive is built (closing client sessions
  without wills, refusing new client connections with `ServerUnavailable` / `ErrorServerNotAvailable`
  and flushing pending writes and metric history), then resumes it; configuration is read in a
  snapshot transaction and retained-message commits are flushed first. A cluster backup pauses
  every member through a distributed maintenance barrier, aborts and resumes all members if a
  member is offline or the topology or coordinator term changes, records the whole cluster's
  configuration database, persistent records and Redis state (`cluster-state.jsonl` with
  `cluster:retained:<shard>` shards, revision counters, cluster identity, membership and node
  records; volatile leases, liveness, coordinator, term and runtime node records are excluded) and
  collects each member's local artefacts bundle under `cluster/nodes/<node-id>.zip`. The new
  `RestoreBackup` control operation and **Restore backup** section of the Backup and template page
  accept a ZIP and a data mode: configuration, database and local files are always overwritten
  (no merge), while **Preserve** leaves stored data, **Restore** clears and imports backup records
  and retained data, and **Clear** removes stored data. A cluster restore requires all members
  running with matching cluster ID and topology: it pauses all nodes, restores shared state and
  each node's local artefacts, reloads and restarts the brokers while the cluster rejoins, then
  resumes service; another cluster or new host uses the offline `--restore` command, which now
  imports cluster state as well. `RestoreBackup` is audited as `backup.restore` and `Restore
  backup` is covered by React tests, `BackupArchiveTests` cluster/local-artefacts tests and a
  live two-node restore verification.

- **MQTT pause, resume and configuration reload.** `ServerControl` adds `pause`, `resume` and
  `reload-configuration` actions with **Pause MQTT**, **Resume MQTT** and **Reload configuration**
  buttons on the Service page. Pause closes client sessions without publishing wills, refuses new
  MQTT 3.x connections with `ErrorServerNotAvailable` and MQTT 5 connections with
  `ServerUnavailable` (CONNACK and DISCONNECT), stops metric-history writes, flushes pending
  session and retained writes, keeps cluster links and the control interface alive, and refuses
  configuration-changing control operations until resumed; bridges reconnects are blocked while
  paused. Cluster maintenance requests and local-artefact collection use new cluster control
  topics with request/reply correlation and a pause watchdog that resumes a member on barrier
  timeout. Reload configuration re-reads the configuration file/database and recreates the MQTT
  server.

### Changed

- **The control API answers with HTTP status codes and an accurate OpenAPI document.**
  Calls are no longer answered with HTTP 200 carrying a `result.success = false` envelope when
  the request never reached the service: an unauthenticated or invalid call is HTTP 401, a
  permission-checked call missing the permission is HTTP 403, a body that fails schema
  conversion is HTTP 400, malformed JSON is HTTP 406, an unknown operation is HTTP 404 and an
  unexpected failure is HTTP 500, each with a JSON fault body `{"error", "status_code",
  "status_text"}`. Operation-level refusals (a named action refused by the service) keep their
  envelope shape and HTTP 200. `GET /api` now serves an OpenAPI 3.0 document built from the
  implementation: exactly the 37 implemented operations, post-only, no security requirement on
  `Login`/`SetupState` and `bearerAuth` on the rest, shared `Error` schema for every non-200
  response, 403 only on the permission-checked operations, and no `basicAuth` on `Login`. A test
  fails if an implemented operation is missing from the spec or an extra path appears.
  `ControlApiClient` and the web interface read the same fault shape; the interface signs out
  on a 401 and shows the server's reason on a refused sign-in.

- **One storage contract for Redis and SQL.** Redis operations, connection lanes, key builders and
  scripts now sit behind the same `StorageBackend` interface as the SQL backends, and cluster
  coordination is its own `ClusterRegistry`. Existing Redis configurations behave as before.
- **Load-test runner metrics and no-SSH runs.** `xmq_runner` now samples broker CPU and RSS from
  `/proc` over SSH instead of subscribing to `$SYS` topics, so older XMQ versions and other brokers
  show live figures too. A managed run on a broker host without passwordless SSH still runs and
  files its scenarios, warning before it starts and recording that broker restart, persistence
  switching and CPU/RSS sampling were skipped.
- **The operator installs as a Helm chart.** `operator/chart/` packages the CRD, the RBAC and the
  manager Deployment as one release; `helm install xmq-operator chart/` replaces the three
  `kubectl apply` steps of the guide. The CRD carries `helm.sh/resource-policy: keep`, so
  `helm uninstall` leaves every `XMQCluster` alive, and `make deploy` still applies the same
  objects by hand.
- **The operator integrates with cert-manager.** When `spec.certManager` is set, the operator
  creates a CA Certificate (`<name>-ca`, isCA) in `caSecret`, a namespace Issuer backed by that
  CA and one Certificate per broker pod signed by that Issuer, so the pod certificates chain to
  the CA certificate the pods mount. The configured Issuer or ClusterIssuer only signs the CA
  Certificate: a `selfSigned` issuer bootstraps the chain, while a `ca` issuer needs its own CA
  Secret to exist beforehand. The init container waits for cert-manager to write
  `tls.crt`/`tls.key` instead of copying `gen-certs.sh`'s `node.crt`/`node.key`, and the pods
  mount only `tls.crt` of the CA Secret, never its private key.
- **Automatic certificate rotation.** The operator watches the CA and per-pod certificate Secrets
  and records their hash on the StatefulSet pod template (`xmq.sptk.net/certificate-hash`). When
  cert-manager renews a Certificate, or a Secret is replaced by hand, the hash changes and
  Kubernetes rolls the pods in order; each init container copies the new key pairs into the
  pod's PVC. cert-manager performs the renewal in `spec.certManager` mode; without it, replacing
  the certificate Secrets triggers the same automatic rollout.
- **Version upgrades in the 1.2 line.** The operator accepts every XMQ 1.2.x version from 1.2.1
  onward instead of only 1.2.1. Changing `spec.version` does not roll pods one at a time: XMQ
  refuses cluster links between different versions, so the operator scales the StatefulSet to 0,
  waits until the old pods are gone, then applies the new image and restores the replica count.
  `UpgradeComplete` and `Ready` are False during the stop and start; an image-only change in the
  same version remains an ordinary rolling update. Upgrading to a new minor line still requires
  an operator update that emits its configuration.
- **Managed Redis and PostgreSQL.** Setting `spec.redis` and/or `spec.postgres` makes the operator
  create a single-instance StatefulSet with a PersistentVolumeClaim and a Service for the
  dependency and point the brokers at it; `credentialsSecret` gains a `database` key for the
  managed PostgreSQL password. `redisURI` and `databaseURI` remain the path to external HA
  services; the managed form has persistent storage but no HA.

### Fixed

- **The setup Job applied a manual selector.** The Job set `spec.selector` without
  `manualSelector: true`, which the API server rejects when the Job is created; the selector is
  now left to Kubernetes. This surfaced once a cluster reached running pods in the envtest suite.

## 1.2.3 — 2026-12-22

Requires SPTK 5.6.25.

### Added

- **Per-bridge TLS and TCP options.** Bridges gain the Mosquitto 2.1 options
  `bridge_insecure` (disable the remote host name check while keeping chain verification),
  `bridge_alpn` (one ALPN protocol offered in the TLS handshake), `bridge_require_ocsp` (require
  a valid stapled OCSP response), `bridge_max_topic_alias` (0..65535, default 10, 0 disables
  incoming aliases; announced as the MQTT 5 TopicAliasMaximum CONNECT property),
  `bridge_outgoing_retain` (default true; false strips the retain bit from every outgoing bridge
  message), `bridge_tcp_keepalive` (seconds; SO_KEEPALIVE and TCP keepalive idle/interval set on
  the connected socket) and `bridge_tcp_user_timeout` (milliseconds; TCP_USER_TIMEOUT on Linux).
  All seven are exposed in the Bridges dialog and documented in the manual. Host name
  verification is now on by default for TLS bridges.

- **Automatic receive thread count and plaintext split.** `server_limits.receive_threads: auto`
  now runs one receive worker per logical CPU core (up to 256) instead of six. Unencrypted
  connections rotate across the first half of those workers; encrypted (TLS and WSS) connections
  may use all of them, preferring the least loaded worker. On an eight-core host the startup line
  reads `8 receive (4 plaintext/encrypted, 4 encrypted)`: the first four serve both plaintext and
  encrypted connections, and the other four are encrypted-only.

- **Byte-based in-flight window (`queue_limits.max_inflight_bytes`).** The byte twin of
  `max_inflight_messages`: caps the payload and topic bytes of outgoing QoS 1 and 2 messages in
  flight on a session at once, so a large window cannot hold megabytes per session. Messages over
  the byte window wait in the queue instead of being dropped, and a single message larger than the
  limit is still allowed through an empty window. `0`, the default, means no limit. Stored with
  the other queue limits in the node row (`queue_max_inflight_bytes`) and exposed on the Server
  Limits screen and through the Control API.

### Fixed

- **`$SYS/broker/messages/stored` is now published.** The counter was declared but never
  updated, so it stayed at zero and the topic never appeared on the wire. It now reports the
  retained messages plus the messages held in session queues (in flight and waiting), is
  republished every `$SYS` scan, and matches the Dashboard's "Stored messages" and Prometheus's
  `xmq_broker_stored_messages`.

### Removed

- **Oracle Linux 9 is no longer supported.** The build farm no longer builds an EL9 image or
  publishes an EL9 package, and the package baseline for it is gone. Oracle Linux 10 remains
  supported.

## 1.2.2 — 2026-12-16

Requires SPTK 5.6.24.

### Added

- **Unix-domain socket listeners.** A listener can name a `path` instead of a `port` and serve
  MQTT over a Unix-domain socket, for a same-host client or a container sidecar that should not
  need a network port. The socket file is created at start and removed at a clean stop, and its
  permissions are the access control: the kernel refuses a process that may not write to the
  file before the broker sees anything. A listener names a port or a path, never both; the path
  must be absolute, its directory must exist, and `--check-config` refuses all of that, a path
  on Windows, and anything a Unix socket cannot honour - TLS material or an encrypted protocol,
  `proxy_protocol`, a whitelist, `bind_ip`. A socket file that already exists at start is
  refused naming the path, its owner and its age, and is never unlinked automatically: it may
  belong to a running broker. At the debug level for `server_connections` the peer's uid, gid
  and pid are logged in place of a peer address. POSIX only. `xmq_con`, `xmq_pub`, `xmq_sub`
  and `xmq_rr` take `--unix <path>` in place of `--host`/`--port`; TLS and automatic reconnect are
  not available over a socket, and a listener's path is refused by `--check-config` with the same
  messages a start uses.

- **Bridge options parity.** Three settings the Mosquitto bridge has and XMQ did not.
  `receive_maximum` is the MQTT 5 window this bridge announces to the remote - how many
  unacknowledged publications it will take at once - so a slow link cannot push an unbounded queue
  into this node; left unset, the client default applies and the remote caps it at its own limit
  anyway. `session_expiry_interval` tells the remote how long the bridge's session there outlives
  a dropped link, so a bridge that is down for a while resumes where it stopped instead of finding
  its queue discarded; unset sends nothing, which is the behaviour every earlier release had.
  `tls_use_os_certs` verifies the remote against this machine's own trust store instead of a CA
  file or the imported peer certificates, for a remote whose certificate comes from a public
  authority. The MQTT 5 client now announces its own Receive Maximum at CONNECT, which it never
  did before - a client that said nothing was silently given the broker's limit.

- **Will Delay Interval.** An MQTT 5 client can ask for its last will to wait: the interval it sets
  in CONNECT is honoured, and the will is published only when it passes. A client that loses its
  link and reconnects within the interval cancels the will, which is the point - a device that was
  away for a moment has not failed. A session that ends before the interval publishes the will
  then, because MQTT asks for the earlier of the two. A DISCONNECT carrying reason 0x04 (*disconnect
  with will message*) publishes it at once, and an ordinary DISCONNECT still discards it. The delay
  belongs to the connection that ended: a new CONNECT replaces the will with the one it carries.

- **Pre-shared keys in the shared database.** A cluster can keep its keys in the
  `xmq_psk_identity` table instead of a file on each node: one row per device, added and removed on
  the SSL Keys page, listed there without their keys. `connections.ssl_keys.psk_source` chooses
  `file` (the default), `database`, or `both`, where the table wins for a repeated identity and the
  collision is logged. A change reaches the other nodes as a cluster message, and each node reads
  only what changed since its last look - a cursor taken from the database's own clock, less a
  window wide enough to cover a write that commits late - so a large table costs the size of the
  change rather than the size of the table. Removed devices stay as tombstones for a week; a node
  away longer, or a link re-attached after an outage, reads the table whole and catches up. The
  keys themselves never travel between nodes: the message only says the table moved on. A key
  proved at a handshake already accepted is not withdrawn by a later change.

- **TLS pre-shared keys.** A client that cannot carry an X.509 certificate can prove itself with
  a key both ends hold: `connections.ssl_keys.psk_file` names a file of `identity:hex-key` lines,
  the shape Mosquitto's `psk_file` has, so a file already in use is uploaded unchanged. A TLS
  listener then admits key clients alongside certificate clients, and the certificate and key
  become optional when only keys are used. An identity the file does not name cannot complete the
  handshake, and a malformed or repeated entry refuses the start with the line number instead of
  coming up and answering nobody. With `use_identity_as_username` on a listener (off by default),
  the identity the client proved becomes its username and the key is the credential - no password
  is asked for, no authenticator is consulted, and topic permissions apply to that name; a
  certificate client on the same listener is unaffected. TLS 1.2 carries these keys: TLS 1.3 moves
  external pre-shared keys to a handshake XMQ does not implement, and a listener that also has a
  certificate keeps 1.3 for its certificate clients. The cipher lists no longer exclude PSK suites.

- **PROXY protocol v1/v2 support.** A listener can be marked as sitting behind a load
  balancer with the `proxy_protocol` option (`none`, `v1`, or `v2`). When set, the server
  reads a PROXY header from the connection before the MQTT/TLS handshake begins, and uses
  the real client address from that header for whitelists, ACL-by-IP, session statistics,
  and logs. The header is parsed as untrusted input: truncated, oversized, duplicate, or
  hostile headers are refused and the connection is closed. The MQTT handshake (including
  TLS) starts only after the header is consumed, so a proxy that pipelines the header with
  the first application packet in one segment does not lose data.

- **`Socket::peek()` in SPTK.** A new method that reads bytes without removing them from
  the stream (MSG_PEEK), used by the PROXY protocol parser to determine the header size
  before consuming it. This prevents application data that follows the header in the same
  TCP segment from being swallowed.

- **PROXY header timeout.** The parser accepts a timeout parameter; XMQ passes 3 seconds
  (the protocol's recommended minimum). A silent client cannot hang the accept loop.

- **Per-listener security options.** A listener can now carry its own `allow_anonymous`,
  `protocol_versions`, `clientid_prefixes`, `allow_zero_length_clientid` and `auto_id_prefix`,
  so an internal trusted port and an edge port for untrusted devices can behave differently on
  the same broker. Every field is optional: absent means the listener inherits the global
  setting, so existing configurations are unchanged. A refusal is sent as an MQTT reason code
  and logged with the listener port. The policy is resolved once per CONNECT by the accepting
  listener's port and adds nothing to the message path.

- **MQTT 5 Assigned Client Identifier.** With `allow_zero_length_clientid` on, a client that
  sends an empty client id with Clean Start=1 is accepted and given a generated name
  (`auto_id_prefix` plus 16 secure hexadecimal characters), returned in the CONNACK as the
  Assigned Client Identifier property (0x12). An empty id with Clean Start=0 is refused
  (0x85). MQTT 3.1.1 takes a generated name with the option and a clean session but carries no
  property; MQTT 3.1 always requires a non-empty id. The feature is opt-in, so the default
  refusal of an empty client id is preserved.

- **`password_expiration` for the user-database extension.** How long, in seconds, a verified
  password is remembered before the account is read from the database again - the account cache
  lifetime, which was a fixed 60 seconds. Every connection inside the window is answered from
  memory, so a burst of clients costs one database read instead of one each; `0` reads the
  account for every connection. It is also the longest an account changed by another node can
  keep working here.

- **The user-database version poll keeps one connection.** It used to open a connection to the
  shared database for every poll - twelve a minute, each a full PostgreSQL handshake - for a
  check that reads one integer. It now holds one and reopens it only after a failure.

- **Systemd watchdog.** The packaged unit now starts the broker with `Type=notify`: the broker
  reports `READY=1` when it is serving, so `systemctl start` waits for a broker that can be
  connected to, and `systemctl status` shows what state it is in. The same notification channel
  carries a `WatchdogSec=30` heartbeat, sent only while the broker's one-second scan keeps
  advancing - a hung broker stops answering, systemd aborts it, and `Restart=always` brings it
  back with the reason in the journal. The broker reports `STOPPING=1` before shutting down, so
  a slow stop is not mistaken for a hang. Outside systemd nothing changes: there is no
  notification socket and no watchdog, and no configuration setting was added - the interval is
  the unit's.

- **Counting the live state: `CountState` and `xmq_query`.** Where `GetStatistics` answers the
  fixed figures, this answers the question asked at the moment: `SELECT COUNT(clients) WHERE
  listener = 'tcp:1883' AND connected = true`, `COUNT(subscriptions) WHERE filter LIKE
  'sensors/%'`, `COUNT(topics) WHERE topic = 'sites/+'`. The answer is one number - there is no
  row-returning form and nothing that writes - so the walk runs over the live state under the
  locks it already takes, with no snapshot built: clients under the session manager's shared
  lock, subscription records as a subscription-tree lookup passes them, topics under the topic
  factory's reader lock. `clients` counts sessions, connected and restored; `subscriptions`
  counts client-and-filter records, not filters; `topics` counts concrete topic names the broker
  has seen, excluding subscription filters and its own `$SYS` and `$cluster` namespaces. A
  `topic` condition is an MQTT filter and matches as one; a `filter` condition is the text the
  client asked for. A write verb, a row request, an unknown field, a value of the wrong type or
  a comparison the field cannot make is refused with the query quoted and what is accepted.
  A stopped broker is reported as such, never as zero. `xmq_query` is the command-line client:
  it prints the number on one line so a script can compare it.

### Changed

- **Duplicate control: `allow_duplicate_messages` and `allow_duplicate_clientids`.** Two booleans
  in `server_limits`, both defaulting to on, so an existing configuration behaves exactly as
  before. With `allow_duplicate_messages` off, a retransmitted QoS 1 or QoS 2 publication - the
  DUP flag set, or a packet id still awaiting its PUBREL - is acknowledged but not delivered to
  subscribers again: the publisher stops retrying and the message arrives once. With
  `allow_duplicate_clientids` off, a second connection carrying a client id that is already
  connected is refused with *identifier rejected* instead of silently taking the session over, so
  the clash is logged rather than discovered from a client that stopped receiving. The refusal is
  decided after authentication, so a caller that never proved who it is hears the authentication
  failure and live client ids cannot be enumerated from outside. Neither
  refusal applies to a session with no live connection - that is a reconnect - and cluster links
  are exempt from both rules: they are how nodes find each other, and their own state traffic is
  QoS 1 between nodes, where a lost acknowledgement must not turn a retransmission into a lost
  retained update. Both are read per CONNECT and per publish, so they take effect without a
  restart, and they are kept with the node's other limits in its settings row when the
  configuration lives in a database. Each node has a row of its own, so a change made here
  applies to this node.

- **`ProxyProtocol::parse()` and `read()` require an explicit version.** The previous
  default `Version::None` meant "guess the version", which contradicted the class's
  documented "never guesses" policy. A listener now names the version it expects, and a
  header of a different version is refused rather than silently parsed.

- **PROXY protocol v2 length field semantics corrected.** The `len` field (bytes 14–15)
  counts the bytes after the 16-byte fixed header — addresses and TLVs together. The
  parser now reads exactly `16 + len` bytes and no more, so pipelined application data
  after the header is untouched.

- **`useLocal()` converts ports to host order.** Previously it returned the socket's
  `sin_port` without `ntohs()`, producing swapped byte order for ports.

- **`"PROXY UNKNOWN"` returns the actual line length.** Previously it returned a hard-coded
  15 bytes, which broke on lines with trailing whitespace.

- **AF_UNIX headers are accepted.** The receiver reads a v2 header of at most 232 bytes — 16
  plus the largest address block the protocol defines (AF_UNIX, 216 bytes) — instead of the
  215-byte cap that refused a valid AF_UNIX header before it could be skipped. A longer header,
  which means TLVs this release does not expose, is refused with an error that says so.

- **A v1 line is recognised inside a larger buffer.** The CRLF search looks only at the first
  107 bytes, so a header the proxy pipelined with a TLS ClientHello is not mistaken for an
  over-long line.

- **Wire integer reads use `memcpy` instead of `reinterpret_cast`.** The previous code
  cast unaligned pointers to `uint32_t*` and `uint16_t*`, which is undefined behavior
  under strict aliasing. Now uses safe copies with `ntohs()`.

- **`MaxV1LineLength` is actually used.** The constant was declared (107 bytes) but
  `findLineEnd()` used a separate local constant; they now agree.

- **The advertised client replaces the connection's address, with no side table.**
  `FastTCPServer::allowConnection()` now receives a mutable `sockaddr_in` and the accepted
  socket, and an override may rewrite the address in place; the allow list, the log lines and
  the session then read the client the header named. XMQ previously parked the parsed header in
  a map keyed by the accepted socket handle, which leaked an entry for a connection that timed
  out before it was built and could hand that address to whichever connection got the handle
  next. The descriptor is now detached on every path of the read, including a failed one, so it
  is closed once.

- **New page `doc/ProxyProtocol.md`.** The listener setting, the allow-list semantics behind a
  proxy and the limits are documented in the manual and on the website's Setup page.

### Fixed

- **A busy connection pool stalled authentication for a minute.** `DatabaseConnectionPoolCore`
  waited for a free connection while holding the mutex that returning a connection needed, so
  once the number of concurrent borrowers passed the number of pooled connections nothing could
  make progress until the acquire timed out. In the broker that showed as every connection being
  refused for a minute at each expiry of the user-database cache - 185 000 refusals in one run -
  with `Failed to create database connection` logged while PostgreSQL was healthy and answering
  in microseconds, and as connection setup taking 1.8 ms instead of 0.4 ms throughout. The wait
  now happens outside the lock, signalled by the release, and a connection is created without it
  (SPTK 5.6.24). The extension also reports the pool's state when it does fail, so the log no
  longer blames a database that was never asked.

- **The record's CPU column was the process's average over its whole life, not the interval's.**
  `xmq_runner` asked `ps -o pcpu`, which reports CPU since the process started: a broker left
  running across a set drags the previous scenario into the next table, and one started for the
  run climbs from zero through it - the 1.2.3-labelled set shows exactly that, 255% in the first
  interval rising to 321% in the last, a mean of 290% over nine intervals, while the same scenario
  on the same stand recorded 516% mean in 1.2.2. The sampler now differences `/proc/<pid>/stat`
  between its own two-second samples and the interval takes the mean of them, restarting from zero
  when the broker's pid changes; that is the quantity `run_scenario_set.py` has always read, so a
  record written in-process and one written through the runner are now the same measurement. A
  series recorded with either reading cannot be compared with one recorded with the other.

### Limitations

- **A PROXY-protocol listener is IPv4 only.** The listeners and their allow lists are IPv4, and
  a `sockaddr_in` cannot carry an IPv6 client. A header that names an IPv6 client is refused
  with a logged error rather than admitted under the proxy's own address.

- **The listener must be reachable by the proxy alone.** With `proxy_protocol` set, the allow
  list filters the address the header names; the proxy's own address is not checked. Firewall
  the port to the proxy, or bind it to the proxy's interface.

## 1.2.1 — 2026-12-07

Requires SPTK 5.6.23.

### Added

- **`xmq_runner --results` lists every filed result set.** One line per broker and version under
  `results/Bench` and `results/AWS`, newest version first within each broker, with F6 comparing
  the chosen row against another result of the same environment. F7 opens the same screen from
  the run-file browser, and F9 shows the About box on every screen.

- **`xmq_runner --compare` accepts an environment prefix.** `AWS:XMQ/1.0.0` reaches the AWS sets,
  which the command could not compare before; a side without a prefix is still a Bench result,
  and a bare version is still `XMQ`/version.

- **The Docker entrypoint checks the finished configuration before starting the server.** A
  `xmq_server -c "$CONF" --check-config` before the run prints the reason and exits if the
  mounted ConfigMap, environment, or file edit left the config unusable, so a bad start reports
  itself instead of bringing the broker up partway.

### Changed

- **`xmq_runner` runs scenarios through the shared `xmq_scn_worker` library.** The load engine is
  no longer a child process whose `INTERVAL` lines are read back from a log: the runner receives
  a typed interval callback, so a run's live table cannot be broken by a change to the text
  format. `xmq_scn` remains the same CLI over the same worker, and Python helpers still prepare
  the host and file the finished record.

- **The live table shows one test of the set at a time.** Every scenario keeps its own intervals,
  so a run of four tests is four tables rather than one table that grows for forty minutes and
  carries the last test's name over everyone's numbers. The arrows still reach the tests already
  finished while the run continues.

- **A record written by `xmq_runner` carries each test's totals.** The table is followed by the
  `Total` and `Average` rows, the `Percentiles` block down to p99.9 and the maximum, and the CPU,
  RSS and interval-p50 summary that `run_scenario_set.py` used to add: a filed result and a
  comparison read those lines, and without them a test measured in-process showed as a dash. The
  header also states the date and the time the campaign started instead of the output directory.

- **The comparison shows p95 next to the average, median and p99.** A scenario that only one of
  the two campaigns ran keeps its row, with dashes where there is no measurement to compare,
  instead of disappearing from the table; a missing measurement is a dash, never a zero.

- **The Kubernetes pilot and the operator drain a broker before stopping it, start it without a
  liveness race, and cannot lose all three pods to a node drain.** The manifests gained a
  `startupProbe`, a `preStop` pause, a 45-second `terminationGracePeriodSeconds`, a
  `PodDisruptionBudget` and `publishNotReadyAddresses` on the headless service; the probe timeouts
  and thresholds are stated instead of inherited.

### Removed

- **Acknowledgement batching (`parameters.ack_batch_size`).** A client now acknowledges every
  received QoS 1 and 2 publication as soon as it is dispatched, one write per acknowledgement.
  The batch deferred acknowledgements until sixteen of them accumulated, and that deferral is a
  deadlock against a broker that waits for the acknowledgement before sending the next
  publication - HiveMQ CE does, one publication at a time, and a HiveMQ subscriber measured zero
  deliveries. Batching saved a write syscall per delivered message on the client and up to 40%
  of server CPU on Fan-Out, and that saving was the behaviour of a client that was not
  acknowledging in time; it is not worth a run that measures nothing on another broker. The
  scenario parameter is gone from the configuration schema, the web API and the WSDL, so a
  scenario file that still sets it must have it removed - an unknown element is refused.

## 1.2.0 — 2026-11-27

Requires SPTK 5.6.22.

### Added

- **Named data integrations.** `message_export` and `log_export` can be configured
  several times in one broker: each **settings set** has its own `extension_instance`
  label, filters, destination, delivery queue and `delivery_queue_path`. Sets are stored
  in the shared configuration database, so renaming one never changes its durable queue
  identity. The Extensions screen lists the named integrations and offers an **Add Data
  Integration** dialog; two sets subscribed to the same topic each receive a copy.

- **Database, HTTP and Kafka export destinations.** A data integration selects
  `db_sink`, `http_sink` or, on Linux builds with librdkafka, `kafka_sink`. Persistent
  delivery gives each set its own SQLite queue, retries with capped backoff, and an
  optional dead-letter topic. The standalone `kafka_source` extension publishes Kafka
  records into MQTT; its TLS check verifies the broker certificate and hostname.

- **JSON Schema validation for incoming publishes.** `xmq_publish_schemas.json` beside
  the broker configuration maps topic filters to Draft 2020-12 schema files. Matching
  publications are validated before delivery and invalid ones are rejected.

- **Optional SQL rules for webhook MQTT messages.** `sql_rule` selects an MQTT topic
  filter, a typed predicate and JSON output fields. The webhook evaluates and renders
  the rule in its worker, without a database or changes to log delivery.

- **MQTT bridge topic mapping.** Optional `local_prefix` and `remote_prefix` settings
  map topic namespaces in both directions. Existing bridges keep their topic names
  unchanged by default. Bridge-to-bridge forwarding remains disabled.

### Changed

- **Extension settings and permissions in the web interface.** Extension configuration
  is split into three pages with two independent switches: one loads an extension, the
  other persists its settings. **Installed Extensions** shows what is actually loaded,
  topic permissions stay in **User Management**, and the redundant ACL editor is gone.
  Required extensions cannot be disabled.

- **The old `webhook` extension is deprecated.** It still works in 1.2.x and will be
  disabled in 1.3; migrate its sources to `message_export` and `log_export`.

### Fixed

- Authentication cache entries are now invalidated together with the user database
  they came from, and LDAP logins no longer stall on WinLDAP timeouts.

## 1.1.2 — 2026-11-20

Requires SPTK 5.6.21.

### Added

- **Certificate-bound MQTT identities and client CRLs (experimental).** In the broker SSL keys,
  `identity_field=cn`, `san_uri` or `san_email` requires exactly one selected certificate value
  matching the MQTT username. `crlfile` enables full-chain CRL verification at every CONNECT;
  revoked certificates and missing, invalid or expired CRLs fail closed. Both policies require
  TLS, a CA file and positive verify depth, and apply to every MQTT listener, bridges and cluster
  links included. Existing password/extension authentication and native topic permissions remain
  in force; this is not passwordless authentication. Defaults preserve existing behaviour.
  SPTK 5.6.21 supplies a locked PEM snapshot of the peer certificate chain. See
  `doc/CertificateIdentity.md` for deployment and limitations: no OCSP, automatic CRL retrieval
  or disconnection of already connected clients.

- **Optional JWT authentication (experimental).** `xmq_jwt` authenticates a client whose MQTT
  password is a JSON Web Token from the customer's identity provider, checking the signature
  locally instead of making a directory round trip per connection. HS256 with a shared secret,
  RS256 and ES256 with a configured PEM key or the issuer's JWKS endpoint, fetched over verified
  TLS and refreshed when a token names a key it does not hold. Only the configured algorithm is
  accepted; `exp` is required, and `iss` and `aud` are checked against the configured values. The
  identity comes from a configurable claim, must match the `jwt/<name>` username the client sends,
  and groups from a string or array claim — including dotted paths such as
  `realm_access.roles` — are mapped to existing XMQ groups, with native Permissions failing
  closed for a token that maps to nothing. Verified tokens and refusals are cached separately for
  60 and 10 seconds, keyed by the identity and a keyed hash of the token, and a key-set outage is
  never cached. The extension ships a declarative form and a manual page; settings, cache
  behaviour and the form may change before the mode is declared stable. See
  `extension/jwt/README.md`.
  JWT and JWKS transport use the paired SPTK 5.6.20; local MQTT acceptance against Keycloak covers
  group permissions, expiry, signing-key rotation and provider outage with decision caching off.
  Verification is offline: there is no provider-side token revocation check, and cached ALLOW
  decisions are not bounded by token expiry.

- **Optional generic HTTP authentication (experimental).** `xmq_http_auth` asks a configurable
  HTTP(S) service whether a client may connect and takes its groups from the answer. The service
  receives the username (with the configurable `http/` prefix stripped), password, client id, peer
  address, MQTT protocol version and whether MQTT is encrypted, and answers `allow` with an optional
  group list, `deny` or `not_handled`; `401`/`403` mean deny. Returned names are used directly as
  XMQ groups, so topic permissions stay in native Permissions and the service never sees a topic.
  HTTPS verifies the certificate chain and host name and requires TLS 1.2; plain HTTP is accepted
  only on loopback. Connect, TLS handshake and HTTP I/O share one deadline, the answer is limited
  to 64 KiB, redirects and compressed responses are rejected, and concurrent requests are bounded.
  ALLOW and DENY decisions are cached separately for 60 and 10 seconds under a keyed hash of the
  credentials; malformed answers, timeouts and outages are never cached and are refused as server
  unavailable rather than admitted. `not_handled` passes the client to the next authenticator in
  configuration order. Ships a declarative form, a README and an isolated broker stand; the mode is
  experimental and its settings may change. See `extension/http-auth/README.md`.

- **Declarative extension forms, without scripts.** An optional `<library>.ui.json` supplies
  sections, conditional visibility/availability, multiline fields and name-to-value presets.
  Invalid or incompatible descriptions fall back to the ordinary settings form. Hidden fields
  retain their values; nothing is saved until Apply. LDAP ships the first form and can also be
  built outside the broker tree against the installed extension SDK alone.

- **Starting points for extension settings.** An extension can now declare presets — named sets of
  settings values that belong together — and the Extensions page offers them as a "Set defaults"
  choice with a Preset button. Choosing one fills the form only: nothing is saved until Apply, so
  what will be stored stays visible, and the button reports what it filled and what already had
  those values. A preset may be linked to one option of a choice setting, and is then applied when
  that option is picked — so the difference between two modes shows in the fields instead of
  hiding behind `auto`. The LDAP form offers **Active Directory** and **LDAP** this way: the
  directory type, the nested-group matching, the account-state check and its attribute and mask
  follow the choice, and an inherited search filter is cleared because it would otherwise override
  the profile. The address, search base, search account, CA, group mappings, transport, login
  prefix, timeouts and cache are the site's and are left alone. ABI 1.5 appends the preset table;
  extensions built against 1.4 remain supported.

- **Every installed extension is listed, whether or not it is configured.** The Extensions page now
  shows libraries found beside the configured ones as stopped, with the version and description they
  report, so one can be switched on from the page instead of staying invisible until somebody writes
  an entry by hand. Enabling writes `xmq_extensions.d/90-<name>.conf`, which becomes that entry's
  home. The accounts database is never offered as an optional switch.

- **Optional LDAP authentication with native group permissions (experimental).** When built with
  OpenLDAP development libraries, `xmq_ldap` searches and binds over verified LDAPS/StartTLS and maps
  direct directory groups to existing XMQ groups. Directory identities use an explicit login prefix;
  their topic access requires an explicit Permissions allow, without local-account group fallback.
  Verified logins and their groups are cached for 60 seconds (`cache_ttl_seconds`, 0 disables) and
  refusals for 10, keyed by a per-process keyed hash of the password; directory outages are never
  cached. A directory profile selects OpenLDAP or Active Directory defaults: AD logs in by
  sAMAccountName or user principal name, follows nested groups through the in-chain matching rule,
  and refuses an account whose `userAccountControl` disabled bit is set. Extension ABI 1.4 adds
  combined authentication/membership; previous-size extension tables remain supported. See
  `extension/ldap/README.md` for the isolated manual test stand and current limits. The AD profile is
  accepted against a Samba AD DC and a Windows Server 2026 domain controller.

- **MQTT over WebSocket and secure WebSocket listeners.** Add listeners with protocol `MQTT+WS` or
  `MQTT+WSS` alongside the existing TCP and TLS listeners. The broker answers the HTTP upgrade,
  negotiates the `mqtt` subprotocol when offered, and carries MQTT packets in binary frames; ping,
  pong and close control frames are handled by the transport. `MQTT+WSS` uses the broker's configured
  TLS key and certificate. See the Setup guide for listener configuration.

- **The broker process's own CPU and memory are published on `$SYS`.** `$SYS/broker/system/cpu/percent`
  carries this process's CPU use as a percentage of one core (rounded to a whole percent, so it may
  exceed 100 on a multi-core machine) and `$SYS/broker/system/memory/rss_bytes` its resident memory.
  Both are read once a second by the same sampler that fills the Prometheus process gauges, so a
  client watching a run over MQTT sees what a scrape would show, without a second port or an SSH
  session on the broker host.

- **`xmq_scn --output runner` reports every closed interval while the run is still going**, as one
  `INTERVAL` line with count, average and p95/p99 latency, rate, and the client process's CPU and
  memory - no progress bar, so a program watching the log can follow a run without parsing frames.
  It covers the publish phase and now the connect phase as well, which reports
  `MEASUREMENT-START` and then its intervals from that run's start, so a connections test is
  visible while it runs rather than only in the table written at the end.

### Fixed

- Authentication refusals now use MQTT 5 CONNACK reason code `0x86` for MQTT 5 clients rather than
  the legacy `0x04`; MQTT 3.x clients retain their protocol's return code.

- **The Windows build of the JWT extension did not link.** JWK key import called SPTK's base64url
  decoder, a free function without the Windows DLL export marker, so `xmq_jwt` failed with an
  unresolved external while every other platform linked. The decoding is now done in the extension,
  with the same refusal of the padded alphabet and of leftover padding bits.

- **A PUBLISH that named its topic only through a topic alias was refused.** MQTT 5 allows the topic
  name to be empty when a topic alias established earlier on the same connection names it; the
  broker rejected the packet while parsing the name, before it could look the alias up, and dropped
  the connection. The name is now resolved from the alias, and a PUBLISH with neither a name nor a
  usable alias is still refused.

- A refused SUBSCRIBE no longer installs the subscription or sends retained messages despite its
  failure SUBACK. The LDAP/native-Permissions acceptance test covers this delivery boundary.

## 1.1.1 — 2026-11-11

Requires SPTK 5.6.19.

### Added

- **A Prometheus metrics endpoint.** Set `prometheus.enabled=true` with `prometheus.bind_ip` and
  `prometheus.port` (default `0.0.0.0:9184`) and the broker answers `GET /metrics` on that
  listener with the Prometheus text exposition format: broker counters, queue depths, connection
  and subscription counts, cluster messages received, and host and process CPU and memory. It is
  off by default, has no TLS and is per node, not cluster-wide. The address and port, and an
  optional HTTP Basic username and password, are edited on the Prometheus page of the configuration
  interface and take effect at once, without restarting MQTT; the password is stored as a one-way
  verifier, and a scrape without valid credentials is answered with `401`. The listener is owned
  for the lifetime of the process, so a scrape reports `xmq_up 0` while MQTT is stopped. See
  [doc/Prometheus.md](doc/Prometheus.md).

- **Structured JSON logs.** `logging.format=json` (or the Format selector on the Logging page)
  writes one JSON object per line to both the log file and stdout: `timestamp`, `level`, `node`,
  the `subject` the broker already knows, `component` for startup and service records, and the
  message text. The default remains `text`, byte for byte as before. A format change takes effect
  at the next start; levels still apply immediately. See
  [the Setup guide](https://xmq.sptk.net/xmq_doc_setup).

- **The Prometheus endpoint answers health probes too.** `GET /healthz` reports that the
  process is alive; `GET /readyz` reports whether MQTT can serve clients, with a `503` and a short
  reason while MQTT is stopped, starting, or while a cluster node does not hold its lease. Both are
  unauthenticated, because a kubelet probe cannot present the metrics password, and neither reveals
  counters or configuration.

- **A ready Prometheus, Loki and Grafana stack.** `docker/observability/` starts XMQ, Prometheus,
  Loki and Grafana together, with provisioned dashboards for metrics and logs, alert rules, and the
  `XMQ_PROMETHEUS`, `XMQ_PROMETHEUS_BIND`, `XMQ_PROMETHEUS_PORT` and `XMQ_LOG_FORMAT` settings for
  the Docker image. Alloy collects the broker's JSON log lines from the container's stdout and
  labels them by `level`, `node`, `subject` and `component`, so an error is one query away from the
  metric that moved. See [its README](docker/observability/README.md).

- **Prometheus reports persistence backpressure and cluster connectivity.** The endpoint exposes
  publisher sessions paused at `max_queued_writes`, the cumulative number of such pauses, registered
  cluster nodes, connected peers and outgoing links. The overview dashboard charts both groups;
  Grafana provisions warnings for sustained publisher pauses and missing cluster peer links. These
  make two operational failures visible without an operator having to infer them from traffic or
  logs.

- **Experimental acknowledgement after durable storage for standalone brokers.** Set
  `persistence.ack_after_store=true` with persistence enabled, `clean_start=false` and
  `max_queued_writes=0`. Persistent deliveries, retained updates/clearings and incoming QoS 2
  receive state commit together, and successful publish acknowledgements wait for local AOF
  fsync through Redis `WAITAOF`. Redis 7.2+ with AOF is required. Storage errors withhold success;
  an ambiguous commit requires restart and recovery. Cluster membership and bridges are rejected
  in this mode. See [the contract and tests](doc/ReliableMessageStore.md) for its boundaries.

### Fixed

- **The metrics endpoint comes back up straight after a restart.** A scrape's connection is closed
  as soon as it has been answered, so the listening port stays in `TIME_WAIT` for a minute, and
  the listener was opened without `SO_REUSEADDR`: a broker restarted within that minute logged
  `Prometheus endpoint did not start: ... the port is already in use by another process` and
  served no `/metrics` until it was restarted again - saving the Prometheus settings had the same
  effect, because the endpoint is replaced. The listener now takes its port the way the MQTT
  listeners do, after the same availability check, which still refuses a port another process is
  already serving.

- **A broker refuses to start when another process already holds one of its listener ports.**
  The listening sockets are opened with `SO_REUSEPORT`, so a second broker with the same
  configuration used to bind the same MQTT, MQTT+SSL and web/control ports successfully and the
  kernel split clients between the two: messages were lost and measurements mixed two processes
  while every log looked healthy. Every enabled listener is now checked before any socket opens,
  on its configured bind address and port, and the start fails naming the listener and address.
  The check is portable: on Windows, where `SO_REUSEPORT` does not exist, the probe uses
  `SO_EXCLUSIVEADDRUSE` so an existing listener still makes the start fail.

- **A large fan-out is actually split across the delivery threads again.** The session-to-shard
  mapping folded the session's address directly, and client sessions come from one allocator size
  class whose stride is a multiple of the shard counts: `address % shardCount` was the same value
  for every subscriber, so the whole fan-out ran on one thread however many delivery threads were
  configured. On the stand's Fan-Out scenario (1000 subscribers, 250 publications/s) the broker's
  own share of the latency, from the reactor wake to the delivery being written, fell from 1.45 ms
  to 0.95 ms at the default two delivery threads and to 0.76 ms at four. The measured
  end-to-end figure did not move, because on that rig the load client owns the other 1.4 ms.

- **A durable broker asks for its acknowledgements one at a time.** A client that batches
  acknowledgements (`parameters.ack_batch_size` in the scenario configuration, default sixteen)
  writes them every sixteen deliveries. Against a durable broker that is not a saving but a window:
  every QoS 1 publication stays in the journal until its subscriber acknowledges it, so sixteen deliveries per
  subscriber waited where one had to, the queue grew for as long as the run lasted, and the
  measured latency followed it. On the stand's 60K persistent scenario the client's interval
  median was 88 ms and the broker's RSS 1246 Mb, against 183 us and 498 Mb with a batch of one.
  The broker now says what its storage is in a CONNACK user property (`$xmq-persistence=durable`)
  when persistence is enabled, and a client that reads it writes each acknowledgement on its own,
  whatever its batching default says - the broker knows what its storage does, the client cannot.
  The batch is configured with `parameters.ack_batch_size`, not an environment variable. Batching
  stays an option everywhere else: two was already worse than one on the same scenario
  (237 us), four was not worth measuring.

### Changed

- **The load generator pays less for its own bookkeeping on the delivery path.** Two changes in
  `xmq_scn`, both measured on the stand under Fan-Out (1000 subscribers, 227k deliveries/s):
  - The two histograms written on every delivery were `std::map`s, charging one tree walk and a
    node allocation per delivery: 2.48% of all machine samples, ~35% of the client's userspace
    CPU, on the path whose latency the tool itself measures. The interval being collected and the
    run total now count into dense vectors whose element per bucket index is the key the map
    folded, with lazy growth capped at a bucket range that covers latencies of about an hour.
    Stored intervals stay sparse. Cost: 0.16% of all samples; medians where compared unchanged.
  - `parameters.ack_batch_size` makes one TCP write carry up to this many acknowledgements instead
    of one write per received message. Its default is 16; the durable broker's CONNACK overrides it
    to 1. At 16 the stand measured Fan-Out 1887 → 1802 µs, P2P 240 → 213 µs, Fan-In 168 → 165 µs,
    the connection scenario untouched (it has no deliveries): the gain is the write and the
    small segments both machines were carrying, not faster acknowledgements. Acknowledgements
    delayed this way wait in the session's buffer until the run's flow of deliveries catches up,
    and a disconnect flushes them.

## 1.1.0 — 2026-11-05

Requires SPTK 5.6.18.

### Added

- **The `webhook` extension posts what the broker accepts to an HTTP(S) endpoint.** It listens on
  the message tap with a topic filter and sends JSON with the payload in base64, so a binary
  message survives; the topic, QoS, retain flag, client id and username travel beside it. A
  configured secret signs the exact body with HMAC-SHA256 in `X-XMQ-Signature`, and 5xx, 429,
  timeout and connection failures are retried with backoff while any other 4xx is not. Delivery is
  at-most-once through a bounded queue, so a slow endpoint never blocks publishing.

- **The webhook can send the broker's own log as a second input.** The `sources` choice picks
  messages, log records or both; `log_min_level` and `log_subjects` narrow the log. The records
  explain why a message never existed: refused connections, denied permissions and extension
  faults. Sending neither is done by disabling the extension, not by a pair of switches.

- **One destination can watch several topic filters.** `topic_filter` is a list: the Extensions
  page shows one field per filter with Add and Remove, and stores it as a JSON array. A message
  matching any item is sent. The tap is registered with those filters rather than with `#`, so a
  topic nobody wants costs a comparison and not a copy of its body.

- **The webhook body is a template, and headers are yours to set.** The default body is
  `{"topic":"{{topic}}","message":"{{message}}","level":"{{level}}"}`: for a message `message`
  is the base64 payload and `level` says `message`, for a log record `topic` is empty and
  `message` is the log text. A template of your own can name `{{id}}`, `{{source}}`,
  `{{timestamp}}`, `{{qos}}`, `{{retain}}`, `{{client_id}}`, `{{username}}`,
  `{{payload_base64}}` and `{{subject}}` as well; every substituted value is JSON-escaped, so a
  quote in a message cannot break the body. `headers` adds request headers such as an
  authorization token, one `Name: value` per item, edited as a list. An early prototype that put
  several destinations in one JSON `destinations` setting is removed: one endpoint per extension
  is the supported shape, and a web server in front of it fans out when several receivers are
  wanted.

- **Extension settings can declare a format, and the interface enforces it.** A setting now carries
  a regular expression, so a URL is a URL and a number is a number: the field refuses what does not
  match before Apply is enabled, and the broker refuses the same value again. The shipped webhook
  declares formats for its URL, topic filter, payload limit, timeout, retries, concurrency, log
  level and log subjects, and `log_min_level` is a choice; the Extensions page also shows the two
  taps' delivered and dropped counters. The extension ABI is now 1.3, so extensions built against
  1.2 have to be rebuilt.

- **The extension is built and packaged on Windows as well as Linux and FreeBSD.** The socket
  layer uses Winsock there and POSIX elsewhere; TLS and the signature are OpenSSL on both. The
  Windows MSI installs `xmq_webhook.dll` and `50-webhook.conf.template` beside the user-database
  extension, and the fragment is still off until an operator sets a URL.

## 1.0.2 — 2026-11-02

Requires SPTK 5.6.17.

### Removed

- **The obsolete cluster invitation workflow.** Nodes join directly using their configurations in
  the shared accounts database. The old Add/Invite/Accept/Decline API, invitation messages and
  invitation storage are removed; schema upgrade drops `xmq_cluster_invitation` and returns old
  invitation states to Standalone without deleting node configurations. Authenticated remote
  Start/Join/Leave/Retire commands remain supported.

### Changed

- **The cluster's database address is at the root of the configuration file.** `cluster.database_uri`
  is now `database_uri`, beside `connections` and `authentication`, because it is what a start reads
  first: the shared database the node's row and its accounts live in. The file no longer keeps the
  cluster section's copy. A file written before this is read from the old place at the next start
  and rewritten with the root one; `authentication.database_uri` is unchanged.

- **`persistence` and `bridges` are stored in the database.** The storage URI was already the
  node's row; `enabled`, `clean_start`, `max_redis_connections` and `max_queued_writes` join it, and
  the bridges are one JSON column, the way the logging section and the listeners are. The file keeps
  none of either: what it has left is the bootstrap - how to reach the database, the keys, and the
  authentication flag. Both are written where the interface changes them, and a row written before
  this migrates at the next start.

- **The web interface's port and scheme are stored in the database.** `web_service.listener_port`
  and `encrypted` are the node's row, beside the listeners; the key and certificate paths stay in
  the file, because they name files on this machine. The Settings screen's web port and the Service
  page's scheme are written there. Moving the interface is still done live - the port is taken and
  the socket replaced while the reply travels on the old one - so no restart is needed; the page
  links to the new address when the port changes.

- **The listeners are stored in the database, and a change to them takes effect at once.** The
  listener array - ports, threads, bind addresses, protocols - is the node's row now, as one JSON
  column, and the file keeps only the keys beside it, whose paths belong to the machine. A port
  added, changed or removed through the interface is opened or closed on the running broker, which
  is what the interface has always done and what the test now checks by connecting to the port
  rather than by reading the configuration back. The Settings screen's MQTT ports are the same
  listeners, so they are written where the listeners live. A row written before this carries none,
  and the file's copy is taken once, at the next start.

- **`Clean start` is on the Settings screen.** It was only on Persistence, which is where it
  belongs by subject and not where it is looked for: the Settings screen edits the storage the
  choice applies to, showed the value in its confirmation, and had no way to change it. It is a
  checkbox beside the Redis settings now, saved with the rest of the screen.

- **The configuration file stops carrying what the database holds.** A node whose accounts live in
  PostgreSQL or MySQL kept its row's settings twice: once in the row, which the broker ran with, and
  once in the file, which it did not - a copy that says one thing beside a broker doing another. Once
  the node has a row, the file is rewritten without `queue_limits`, `server_limits`, `logging` and the
  cluster fields the row owns, and keeps only what it decides: the listeners, the keys, the bridges,
  the rest of `persistence`, and `authentication.database_uri`, without which the row cannot be
  reached. The shape has a name in the WSDL, `StartupSettings`, and the loader accepts either shape -
  so a file written before this one, a `--reset-configuration` file and a node with local accounts
  all keep working as they did. `cluster.nodes` and the runtime fields of `this_node` are no longer
  written at all: they were the cluster's live state leaking into a file.

- **The Dashboard asks before a start or a stop, and offers to discard the stored state.** A start
  used to warn that it would discard this node's sessions and queued messages when
  `persistence.clean_start` was set, and left nowhere to say "not this time" - the setting had to
  be found and changed on another page first, and it was about to become one more thing kept in the
  node's database row. Both actions now open one window: "Please confirm that you want to
  (re)start service", with a tick "Clean broker/cluster state" that starts at the configured
  `clean_start` for a start and clear for a stop. The answer is sent with the request and applies
  to that action alone - `ServerControl` carries an optional `clean_state` which the server uses
  instead of the setting - so the configuration is neither changed nor consulted for it. A stop
  with the tick set drops this node's stored sessions and queued messages after the broker has
  stopped, the same way a clean start drops them before it restores anything; a stop without it
  keeps them, which is what makes stop-then-start a pause.

- **`queue_limits` is stored in the database, not only in the configuration file.** On a node
  whose accounts database is PostgreSQL or MySQL, the three values live in the node's row in
  `xmq_node` (`queue_max_size`, `queue_max_inflight`, `queue_max_bytes`): written from the
  configuration at the node's first start, read back in place of the file from then on, and
  written there when they are changed in the interface. A node whose row was written before these
  columns existed stores nothing for them and keeps reading the file, so upgrading does not reset
  the limits of a node already running. SQLite nodes are unchanged: one machine's file is that
  machine's configuration.

- **`server_limits` is stored in the database too.** The thread counts (`send_threads`,
  `receive_threads`, `delivery_threads`, "auto" or a number), `max_topic_alias` and
  `max_packet_size` are columns of the node's row, written from the configuration when the row is
  created and read in place of the file afterwards. The thread counts are read when the broker
  builds its pools, so changing them takes effect at the next start; the two advertised limits are
  read for every CONNACK and apply from the next connection on. As with the other sections, a row
  that predates the columns stores nothing and keeps the file in charge - an upgrade does not
  re-limit a node that is already running.

- **A row is written by the part of the code that owns each column.** The logging section has its
  own statement now, instead of travelling in the twenty-parameter update that rewrites the whole
  row. That is where a defect of the MySQL driver showed itself: a text longer than its 256-byte
  fetch buffer was truncated and reported at its full length, so the section came back with zeros
  after byte 256 and, written to the same column, was refused as invalid text. The driver is fixed
  in SPTK 5.6.17; the split remains because each writer saying what it owns is easier to follow.

- **The logging section is stored in the database too.** On a node with a PostgreSQL or MySQL
  accounts database, `logging` - the destination, how many logs to keep, the minimum level and the
  per-subject levels - lives in the node's row as one JSON column, written from the configuration
  at the first start and read in place of the file from then on. It is one column rather than one
  per subject, so adding a log subject does not mean a schema change. A row written before the
  column existed stores nothing and keeps reading the file.

- **`queue_limits` bounds the whole session, not the queue behind the window.** `max_size` and
  `max_bytes` counted only the messages waiting for a free in-flight slot, so a session could hold
  its `Receive Maximum` (up to 128, the shipped cap) more messages, of any size, before either limit
  was consulted: the shipped 1024 messages were 1152 in practice, and the byte limit said nothing
  at all about the window. Both limits now count what is in flight as well, and each is applied on
  its own - a session holds at most `max_size` messages and at most `max_bytes` bytes, and whichever
  it reaches first refuses the next message. `max_inflight_messages` stays what it was, the
  protocol's window, and no longer hides a second queue behind it. Messages already queued when a
  limit is lowered are not thrown away: the limits decide what is accepted.

### Fixed

- **A new installation gets the persistence profile the measurements use.** The template a fresh
  installation is created from still said `max_redis_connections` 32 and `max_queued_writes` 100;
  the built-in default was corrected to 2 and 1000 in 0.9.19, but the shipped template was not. At
  60,000 persistent messages a second the 100-message window fills at once and the broker stops
  reading publishers: a run measured a median of 268 seconds instead of 234 microseconds. New
  installations now start at 2 and 1000; an existing configuration keeps the values it has.

- **A node that has left the cluster no longer remains in its peers' lists.** A detach closes the
  links its `DetachNodeRequest` travels on, and the request could be lost in that close: the node
  that stayed kept a record of a peer that had gone, its links still reporting themselves
  connected, so the count of cluster nodes never returned to zero. The link keeper now drops the
  record of a node that is not a live cluster member, whatever its links say. Closing those links
  also no longer holds the node's own lock, which a link's receive thread needs to name the node it
  is delivering for: the close waited for that thread and the thread waited for the lock, so the
  record was never removed. Found by the intermittent FreeBSD failure of
  `XMQ_ClusterTests.attachAndDetachToCluster` (one failure in the 2026-11-01 farm run).

- **The Windows unit-test target no longer links duplicate `std::string` definitions.** The
  whitelist header now sees SPTK's import declaration before including the standard string header.

- **Stopping a controller no longer reopens its log from reset settings.** Retiring a node
  configuration can reset its in-memory log path to the installation default. Shutdown keeps
  the existing log engine instead of opening a new file, which could fail with a permission
  error and terminate an otherwise successful shutdown on an unprivileged installation.

- **A node whose configuration file names no listeners keeps serving on its default one.** A node
  with its row in a shared database keeps a bootstrap-only file, and the default listener that file
  leaves it with was written to the row without `enable` set; JSON writes an unset boolean as
  `false`, so the next start read back a listener disabled by nobody and opened no port at all. The
  row now records that listener as enabled, which is what the file has always meant by the omission.

- **`xmq_server --reset-configuration` resets what the node runs with, including what is stored in
  the database.** On a node whose accounts live in PostgreSQL or MySQL, part of the configuration
  is in that database: the storage, the cluster switches, the queue and server limits, the logging.
  Replacing the file alone left those in place, and the next start with the same database found the
  node's row and put all of them back - a reset that undid itself while the file said defaults. The
  row is now retired first, the same way the cluster screen retires one, and a database that cannot
  be reached stops the reset before it changes anything rather than leaving that trap behind.

- **A failed batched write no longer closes the connection that replaced it.** The send batch read
  the session's socket and the session's connection as two separate answers. A takeover landing
  between the two put the old socket in the batch together with the new connection, so a write that
  failed on the dead socket closed the live one: the client had its CONNECT answered, believed
  itself connected, and the broker read nothing more from it. Both are now taken from one answer,
  the connection, and the socket from that. Found by a soak of the reconnect-churn test once it
  began asserting that its resubscription had been acknowledged - cycle 126 of one run reported
  close site 5, the batched write, with no subscriptions left.

- **A client that reconnects immediately after DISCONNECT keeps its new connection.** The
  DISCONNECT is read from the old connection but handled later - logging, an extension's handler
  and reading its properties all take time - and a takeover landing in between could move the
  session to the replacement socket first. The handler then asked the session which connection to
  close, got the replacement, and closed that: the client had its CONNECT answered and believed
  itself connected, while the broker read nothing more from it and its next message failed with
  "Not connected". The handler now closes the connection the bytes were read from. Reproduced by
  running the reconnect-churn test with a publish on one loaded core, about once per 100-200 runs;
  with the fix, 1000 runs under that load produced none.

- **`$SYS/broker/messages/publish/dropped` counts the drops now.** The metric, and the
  `messages_publish_dropped` field of the control API that reads it, were declared, published and
  never incremented: a broker whose queue limits refused a publish still reported 0, and the only
  trace was the warning line in the log. The count is fed from both places a publish is refused -
  the check before the delivery record is made and the queue's own refusal - so it agrees with the
  log instead of trailing it. An operator watching the limit work is the point of having it;
  without the counter, tuning `queue_limits` meant reading the log.

## 1.0.1 — 2026-10-29

### Added

- **A listener can be restricted to a list of IP addresses.** `whitelist` on a listener is a
  comma-separated list of IPv4 addresses, each with an optional prefix length
  (`10.1.1.1/24,10.1.2.123/32,10.1.1.242`), and the connection interface edits it beside the bind
  address. Empty means anyone may connect, which is what every listener had before; a non-empty list
  admits a connection when one of its entries matches and refuses the rest on accept, before a
  session is made. The list is parsed once, when the listener changes, so the accept path compares a
  masked address rather than parsing text per connection. The web interface has the same list
  (`web_service.whitelist`), and both are stored in the node's row with the rest of the listener and
  service settings. A list that does not parse is refused by the interface instead of being saved.

Requires SPTK 5.6.16.

### Added

- **`xmq_server --check-config` checks a configuration before it is used.** It reads the file
  selected by `-c`, resolves the same placeholders a start does, and validates syntax, field
  types and values that have a range - without starting MQTT, opening a database or changing the
  file. A port outside 1-65535 or a thread count outside `auto`, 0 and 1-256 is refused with the
  key's name, and a key nothing reads is reported as a warning instead of being silently ignored.
- **A configuration that cannot be read starts from the last good copy.** The last configuration
  that brought MQTT up is kept beside the file as `xmq_server.conf.lastgood`; when the configured
  file is broken, the broker starts on that copy, writes the reason to the log, and a later save
  repairs the configured file. Previously the copy existed only for rolling back a failed cluster
  join, so a hand edit that broke the file left nothing to start from.

### Changed

- **`xmq_scn` reports per-message latency percentiles and how often its pacing fell behind.** A
  run now ends with p50, p90, p95, p99 and p99.9 of the individual deliveries, not only interval
  means, and with the number of times `PaceMaker` re-based its schedule because the generator could
  not keep the requested rate. A non-zero count means the offered load was lower for part of the
  run and the latency figures are optimistic - coordinated omission made visible instead of silent.
- **A delivery is paired with its own send by a sequence number, not by arrival order.** The first
  four payload bytes carry a 32-bit sequence; a lost or reordered message no longer shifts every
  later latency, which is what made EMQX's fan-in rerun look like a constant 126 seconds. A
  delivery with no matching send is reported as unmatched instead of being paired with a stranger.
- **`xmq_scn` warms up for 30 seconds before measuring.** The same clients, topics and rate run
  first with samples and counts discarded (`--warmup`, 0 disables), so the reported window does
  not begin with a cold broker or a cold client loop.
- **A configuration is validated before it is saved, not only before it is loaded.** An edit
  through the configuration interface that would stop the next start is refused with the key's
  name instead of being written to disk and caught on the reload that follows.
- **The XMQ package carries the SPTK libraries it needs, but not in `lib/xmq-sptk`.** They are
  installed into the prefix's `lib` beside XMQ and are part of the XMQ package; SPTK is not a
  package dependency. A development install under `$HOME` uses the SPTK already installed there
  and copies nothing.
- **Configuration and accounts files are written through a temporary file and renamed.** A crash
  in the middle of a save leaves the previous file intact rather than a truncated one, which is
  what a broker and the interface could no longer read.
- **A reconnecting load client no longer needs a thread per client.** `xmq_scn` used to start a
  `std::thread` for every client that lost its connection, sleeping in 200 ms steps between
  attempts; 120,000 persistent sessions coming back after a broker restart meant 120,000 threads
  and 600,000 wake-ups a second, and the client died with `Resource temporarily unavailable`
  before it could measure anything. One shared scheduler now holds the deadlines, a single
  `SocketEvents` reactor waits for the non-blocking connects, and a small worker pool runs what
  still blocks - the TLS handshake, the CONNECT and the wait for its answer. Connect completion
  comes from SPTK `5.6.16`, whose socket pool now reports writability when asked. Backoff,
  jitter, the attempt limit and one-attempt-at-a-time per client are unchanged. Verified with
  120,000 sessions: the broker is repopulated without the client falling over, and the full rate
  returns about 40 seconds after the restart on the two-machine stand.

### Fixed

- **`queue_limits` now bounds what a slow subscriber makes the broker hold.** `max_size` was read,
  validated and shown in the interface but applied nowhere, and the in-flight window was taken
  from the client's `Receive Maximum` (32 768 when the client sent none) rather than from
  `max_inflight_messages`. A subscriber that stopped reading grew its queue until the node ran
  out of memory: on a two-node Windows cluster, 3000 subscriptions fanned out to one topic took
  each broker to 16-17 GB of virtual memory and stopped both services. `max_size` is now enforced
  per session, `max_bytes` bounds the same queue in payload and topic bytes, and
  `max_inflight_messages` caps the window the client asked for. The newest message is dropped
  when the queue is full, because what is already queued has waited longest, and the drop is
  logged once and then every 1000 messages. Defaults are 16 384 messages, no byte limit and 1024
  in flight; the shipped configuration uses 1024 messages, 1 MiB and 128 in flight.

## 1.0.0 — 2026-10-17

Requires SPTK 5.6.15.

### Changed

- **A cluster has a coordinator, and a node serves clients while it reaches Redis.** The shared
  Redis storage is the arbiter: the first node of a cluster becomes coordinator, and when it goes
  the next one in join order takes over in a new term, unseen by clients. Each node renews its own
  client-service lease there, `cluster.lease_seconds` (10 by default). A node that cannot reach
  Redis for longer than that disconnects its clients and refuses new ones as "server unavailable"
  until it can. A cluster admits at most 10 nodes.
- **Cluster nodes have a GUID and join through the shared storage.** A node makes its GUID on its
  first start and keeps it in `xmq_node.id` beside its configuration. With `cluster.enabled`, it
  joins the cluster in its Redis database by itself - finding the other nodes there - or forms one;
  a member that starts again rejoins the same way. A node may not take another node's name, a node
  running elsewhere already does not start again, and a node that is not a cluster node refuses to
  start on a database a cluster uses.
- **A node whose accounts database differs from the others' is refused at attach.** The URI of the
  authentication database travels in the attach request and is compared, as the shared storage was
  already: without it a node could keep a local SQLite of its own, and its users would be unknown to
  the rest of the cluster.
- **A session lives on one cluster node, and moves to the node its client connects to.** Redis
  records which node serves each session. A client connecting to another node takes its persistent
  session along - subscriptions and queued messages - and the node it leaves disconnects it and
  lets the session go first. A session whose node is gone is taken over the same way.
- **Cluster links require MQTT+SSL.** The reserved `cluster` account is refused on plain MQTT
  connections. A node advertises its TLS endpoint, and outgoing links use the local node's keys
  and certificate verification settings. Existing experimental cluster configurations must set
  `cluster.this_node.host_port` to the reachable TLS listener before joining.
- **Persistent clients connect without any thread waiting for Redis.** The broker looked a
  connecting client's stored session up with a synchronous request, one at a time per connection,
  and with Redis syncing every write to disk (`appendfsync always`) each answer waited for a flush.
  On a disk slow to flush the authentication queue overflowed and connections were refused - 32 000
  of 40 000 on a USB hard disk. The lookup is now asynchronous and the CONNECT is finished when the
  answer comes: no refusals on the same disk.
- **A message's persistence record waits 10 ms before it is written**, and a record whose message
  has been acknowledged by then is never written at all. It was 1 ms, and a record queued just
  before a flush was written at once, so under a burst nearly every record reached Redis; on a slow
  disk that filled `max_queued_writes` and the broker never caught up. A waiting record counts
  against `max_queued_writes`, so what a crash can lose is unchanged. With Redis syncing every
  write, 40 000 persistent messages a second now run at 159 µs on a USB hard disk, where 0.9.19
  managed 1 500 a second.

- **`xmq_server --set-password` asks for the password at a terminal**, and does not echo it,
  as `passwd` does. From a pipe it reads standard input as before.
- **The thread counts behind `auto` are four send, six receive and four delivery.** They were a
  logarithm of the host's physical core count, which came to three, four and two on the eight-core
  machines the tests run on. A Point-To-Point over TLS at 100 000 connections is the case that got
  wrong: TLS decryption happens on the receive path, and four receive threads left that scenario at
  549 µs against FlashMQ's 254 µs, where six gave 273 µs. The delivery count, two while the send and
  receive counts were three and four, then became the one holding a Fan-Out back, and four workers
  recovered it. The trade is real and deliberate - the plain-text
  scenarios are 3 to 18 per cent behind what the older counts managed - and a receive count that
  follows the load rather than a setting is 1.0.0 work. `auto` no longer reads the core count and
  the startup line no longer names one; a configuration that leaves the keys out gets four, six and
  four as well.

### Removed

- **The Docker image's `XMQ_ADMIN_PASSWORD`.** It set the administrator's password on every
  start, so a password changed in the configuration interface came back after a restart, and
  it sat in plain sight in `docker inspect`. The password is set the way it is on any other
  installation, once, and kept in the `/etc/xmq` volume:
  `docker exec -it <container> xmq_server --set-password admin`, then `docker restart`.
  **A container started with `XMQ_ADMIN_PASSWORD` and no volume** has no administrator
  password after the upgrade.

### Fixed

- **On Windows, a client that failed the TLS handshake brought the broker down.** The accepted
  socket was closed twice, the second time with a C runtime call meant for files, which ends the
  process. A port scanner on the TLS port was enough. On Linux and FreeBSD the second close was
  harmless unless another connection had been given the same descriptor in between - then that
  connection was closed instead. Every accepted socket is now closed exactly once.
- **MQTT client shutdown retains callbacks still executing.** Concurrent receive and
  disconnect could clear a callback while it was running, or destroy the client before
  its receiver returned. This could crash during reconnects and bridge rebuilds.
- **RPM installation alongside SPTK.** Bundled SPTK libraries no longer create duplicate
  `/usr/lib/.build-id` links that conflict with the standalone SPTK packages.
- **A cluster node whose coordinator step lost Redis never came back.** The step's catch block
  disconnected, `connectRedis()` saw that and reconnected, and the next step could fail and do the
  same again. The connection is kept open across failures now: the step waits its tick out and tries
  again, and while it waits the node is offline with the lease it already held.
- **The broker's thread pool is a static `shared_ptr` instead of a static object.** The order the
  compiler chose for the static destructors ran the pool down while it was still in use, and the
  cluster tests segfaulted on el9 and el10. The pool outlives its users now.

## 0.9.19 — 2026-09-30

Requires SPTK 5.6.13.

### Changed

- **`SIGHUP` reloads instead of stopping the broker.** It shared a handler with `SIGTERM`/`SIGINT`,
  so a `SIGHUP` - the conventional "reload configuration, reopen the log" signal for a daemon - shut
  the broker down silently instead. It now re-reads extension configuration and rotates the log,
  the same operation the daily rotation performs, on demand; the process stays up, and the handler
  stays installed, so a second `SIGHUP` does another reload rather than falling through to the
  signal's default action.
- **Persistent messages are delivered on the receive thread, like all others.** They used to go through
  the delivery pool, which acknowledged the publisher before the message's record reached Redis and
  then let the pool's queue grow without limit while Redis fell behind - so a crash could lose more
  than `persistence.max_queued_writes` promised. Now the window holds: a full window pauses the
  publisher instead of queueing past it: that publisher's connection is not read until Redis catches
  up, TCP slows it down, and every other connection is read as usual. A broker with a bridge running or other cluster nodes still
  delivers through the pool, as do messages arriving from a bridge or another node: delivering into a
  bridge can wait on a remote broker, which a receive thread must not. `server_limits.delivery_threads`
  sizes the pool for those cases only.
- **Persistent Point-To-Point runs at 60 000 messages a second with sub-millisecond latency.** On the
  test bench, with Redis writing its append-only file once a second, the median is 199 µs and no
  minute averages above 1.2 ms - twice the 30 000 a second where 0.9.17 stopped. With Redis syncing every write to disk (`appendfsync always`) it holds 40 000 a
  second at 237 µs on an NVMe disk; on a disk slow to flush, persistent clients connect too slowly -
  issue #1, for 1.0.0. Three changes make up the difference:
  - SPTK 5.6.13 keeps many batches of Redis commands in flight on a connection instead of waiting for
    each batch's replies before sending the next;
  - the broker shares `persistence.max_redis_connections` Redis connections between its threads
    instead of opening one per thread - the setting was read and then ignored. It defaults to 2,
    which measured best; an existing configuration probably says 32, and is better at 2;
  - a message's record is written a millisecond after the delivery, and not at all when the
    subscriber has acknowledged it by then - which with connected subscribers is nearly always -
    so most messages cost Redis nothing, rather than a write and a delete each.
- **`persistence.max_queued_writes` defaults to 1000.** The configuration a new installation is created
  with said 0 - every message waiting for its own Redis write, which caps a broker at a few tens of
  thousands of persistent messages a second and, with delivery now on the receive thread, holds that
  thread for each write. 1000 is under 20 ms of traffic at 60 000 messages a second. **An existing
  configuration keeps the value it has**: the file is created once, on first start, and upgrades do
  not touch it. Set it to 1000 by hand to get the numbers above.
- **What a crash can lose depends on Redis as well as the broker.** `persistence.max_queued_writes`
  bounds the messages the broker has acknowledged but Redis has not yet confirmed. Redis's own setting
  decides what it loses when the machine does: with `appendfsync always` nothing, with `everysec` up
  to a second of writes, and with snapshots only (Redis's default) everything since the last snapshot.
  Run Redis with `appendonly yes` for the window to mean what it says.

### Fixed

- **A client resuming its session could crash the broker.** A client reconnecting with a persistent
  session (clean session / clean start off) whose subscriptions matched a retained message published
  with QoS 1 or 2 aborted the broker: the retained messages were sent while the session's lock was
  held, and delivering them took the same lock again. No restart was needed - an ordinary reconnect
  did it.
- **Retained messages are sent only in answer to SUBSCRIBE.** A resumed session was sent every retained
  message its restored subscriptions matched, as if it had subscribed again. MQTT sends retained
  messages when a subscription is made and at no other time.
- **Retain handling 1 ("send only if the subscription is new") now asks exactly that.** It checked
  whether a retained message had been sent on the subscription before, so a subscription made before
  anything was retained got the retained message again on every repeated SUBSCRIBE.

## 0.9.18 — 2026-09-28

Requires SPTK 5.6.12.

Point-To-Point, mostly: a broker that no longer pins itself to half the machine, a delivery pool sized
for the work instead of a constant from before anything was measured, and a message path that stopped
allocating to decide who receives a message. The broker also says, for the first time, how much work
is waiting inside it.

### Changed

- **CPU affinity is off by default.** The broker used to restrict itself to one hardware thread per
  physical core, leaving the hyperthread siblings unused. On the test bench that cap was the whole
  of a latency cliff: Point-To-Point held 0.8 ms at 100 000 messages a second and 158 ms at
  125 000, with five of eight CPUs idle - two thirds of the *permitted* CPUs were busy, which is what
  the old reading missed. Without it the same runs go 125 000 a second normally and 150 000 well,
  within 3% of FlashMQ on the same client and scenario. `--use-cpu-affinity` turns pinning back on.
  **`--no-cpu-affinity` is gone and is now rejected as an unknown option**, so a start-up script
  still passing it will stop the broker from starting.
- **The delivery pool is a setting, `server_limits.delivery_threads`, and defaults to two workers.**
  It was a fixed 16 - two per core on an eight-thread machine, so a hand-off usually had to wake a
  sleeping worker rather than find an idle one. `auto`, `0` or an absent setting means two; an
  explicit number is honoured. One worker gives the lowest Point-To-Point latency but costs the other
  scenarios; two to four is the range to choose from. It is on the Server Limits screen, and the
  start-up log says what it resolved to.
- **A delivery worker drains what is queued in one go**, up to 32 tasks per acquisition of the queue's
  lock. It never waits to fill the batch, so sparse traffic keeps the latency of a single hand-off.
- **A message is delivered on the thread that received it** when the broker runs alone: no persistent
  store, no bridge and no cluster node. It used to be handed to a delivery worker, and that hand-off was
  most of what the broker spent on a Point-To-Point message. When any of the three is present the
  delivery pool is used as before, because writing to a store or to a remote broker can block, and a
  receive thread that blocks stops reading every session it serves. A publisher's PUBACK now follows
  the delivery instead of preceding it.
- **`receive_threads` is four, and `auto` means at least four.** The receive threads now also match
  and deliver, so three left them the narrowest stage. The shipped `xmq_server.conf` says 4; a
  configuration file that already names a number keeps it.
- **Counting traffic no longer takes a lock on the message path.**
- **Six allocations per message fewer, 12.24 down to 6.24** on a Point-To-Point QoS 1 message. The
  subscription search and the per-subscription visit took their callback through
  `const std::function&`, which builds a heap copy of any lambda capturing more than sixteen bytes on
  every call; they take a two-pointer `FunctionRef` now. The list of sessions a message goes to was a
  `std::map`, a node per recipient - a vector now, reused by each delivery thread from message to
  message, merged only when a session matched twice. A message delivery and its control block are one
  allocation, and packets no longer allocate a byte when they are moved. Measured on the bench at
  150 000 messages a second, five runs a side: broker CPU 5.87 to 5.81 cores, lower in every one of
  25 pairings; latency 416 to 367 &micro;s, likely but not proven - the bench moves by more than that
  between runs of one binary.
- **The latency breakdown no longer prints nonsense when the broker was not started with
  `XMQ_LATENCY_TRACE`.** The broker stamps the moment the reactor woke a session only with that
  variable set in its own environment; without it the two phases that depend on the stamp came out as
  numbers of a few trillion microseconds, because a missing stamp was summed as an absolute time of
  zero. They now print `n/a` and say why, and every other phase is measured as before.
- **The control service runs one worker and one accept thread**, where it ran four of each. Its
  requests are an administrator's - short reads, the occasional write, a dashboard polling on a timer
  - and nothing it serves streams, so no request can hold a worker open.

### Added

- **The broker reports how much work is waiting in each of its three queues**: the session receive
  and send queues, summed over their pools, and the delivery queue. Sampled once a second by the
  existing metrics scan, never on the message path, because reading a queue's size takes the lock its
  push and pop take. They are on `$SYS/broker/queues/{receive,send,delivery}/length`, in
  `GetStatistics` as `queue_receive`, `queue_send` and `queue_delivery`, and in a Queues panel on the
  dashboard. The counters said what the broker had done; these say whether it is keeping up.
- **`xmq_scn` says so when its source addresses are on a tunnel.** A load client bound to a VPN
  interface measures the tunnel, not the broker, and the runs it produces look like a slow server
  rather than a misdirected client. It now names the interface it will send from and warns when
  that interface is a tunnel (`tun`, `tap`, `wg`, `nordlynx`, `ppp`, `utun`).
- **The log says which signal stopped the broker**: `Received SIGTERM (15), stopping the server.`,
  the line before `Server stopped.` A clean stop with no reason beside it reads as the broker
  deciding to quit - on an AWS campaign three restarts by `needrestart`, during unattended upgrades,
  looked exactly like that until the system journal was read.

### Build

- **Unit tests are kept out of the production install.**
- **React dependencies install one at a time**, so parallel builds stop racing each other in
  `node_modules`.

## 0.9.17 — 2026-09-18

Requires SPTK 5.6.11.

MQTT 5 properties, mostly: what the broker tells a client about itself, what it keeps of what a
client tells it, and what it costs to carry. The thread counts stop being a number somebody has to
know, and the load tools learn to send properties so the two can be measured against each other.

### Added

- **`send_threads` and `receive_threads` accept `auto`.** The broker counts the physical cores and
  picks from them, so a configuration no longer carries a number chosen for somebody else's
  machine. `0` means the same thing, and an explicit number is still honoured. The template shipped
  8 and 8; on a 16-vCPU AWS instance the measured optimum is 3, and on the same instance a Fan-Out
  run at 8 send threads and one at 3 differ by 3175 against 1909&micro;s. The startup log says what
  it resolved to and what it counted.
- **`xmq_pub` and `xmq_scn` send message properties**, with `-D connect <name> <value>` and
  `-D publish <name> <value>` naming the packet each belongs to. A user property is a pair, written
  `-D publish user-property name=value`.
- **A scenario declares its own properties**, in `connect_properties` and `publish_properties` on a
  client group. Both are lists, because MQTT 5 lets a user property repeat and keeps its order. The
  command line wins where the two name the same property.
- **The scenario-set runner records what the broker cost**, not only what the client saw:
  `--stats-host` names the machine it runs on and `--stats-process` the process to watch, so the
  same runner measures a rival broker the same way. Mean and peak CPU and peak RSS go into each
  scenario's block.
- **The broker warns at start-up about a network card that will cap it.** When an interface its
  listeners use has a single receive queue, no receive packet steering, and the machine has more than
  two CPUs, the log says so and links the user manual's new section on enabling RPS. Such a card runs
  the receive path of every client on one CPU; on the test bench it dropped 255 891 frames a second
  at 100 000 messages a second, and clients were closed for keep-alive timeouts although they were
  sending. With RPS the drops went to zero. Linux only; the manual covers FreeBSD and Windows.
- **The broker and the load tools can choose their CPUs when asked.** On
  a machine with cores of different speeds, or with hyper-threading, the startup line now says what
  was picked and why - `4 of 8 permitted hardware threads (CPUs 0,1,2,3): the 4 fastest cores
  (5100 MHz against 3700)`. `xmq_scn` does the same, because a load client that wanders across
  efficiency cores measures its own scheduling as latency. CPU affinity is off by default;
  `--use-cpu-affinity` turns it on in both programs, and the option exists only where the system can
  honour it. It was worth 4-7% on the hybrid bench client, while on a c5n.4xlarge, whose sixteen
  vCPUs are identical, it was worth 0.8%.

### Changed

- **Message properties are held as MQTT 5 wire bytes and an index**, in place of two hash maps and
  a map of user properties. Reading a message copies the block and walks it once, decoding nothing
  until it is asked for; writing copies it back out. A set that fits inside the message - which is
  nearly all of them - costs no allocation at all, where six properties used to cost seven
  allocations to build and seven frees to destroy.

  Measured on the bench, 500 000 MQTT 5 connections: 45.1 allocations per connection against 38.1,
  and 7422 bytes against 7222. On a 50 000 message/s Point-To-Point run carrying three properties
  per message: 25.3% fewer allocations, 22.5% fewer bytes, and 2.5% less broker CPU. Latency is
  unchanged, and on a delivery-heavy Fan-Out run so is CPU.
- **The package carries its SPTK privately and loads exactly that release.** The bundled SPTK
  libraries used to go into the prefix's shared `lib/`. There they replaced the SPTK of every other
  program on the machine, and they collided with SPTK's own packages, so the two could not be
  installed together. They now live in `lib/xmq-sptk`, which no search path names except XMQ's own.
  SPTK's soname carries its whole version (`libsputil5.so.5.6.11`), and every installed program finds
  its libraries through an RPATH that `LD_LIBRARY_PATH` cannot override. The utilities, which had no
  SPTK path at all, get the same RPATH. The build accepts only the SPTK release it names, so a
  broker cannot start against a different one. Each package is inspected for both at build time.
- **A session's queue of waiting messages is built when the first message waits.** Every session
  carried one from the moment it connected, and an empty `std::deque` is not free: it allocates its
  map and a first block as it is constructed. Most sessions never fill their in-flight window at
  all. Measured on 500 000 connections: exactly two allocations and 648 bytes per connection fewer,
  and 657 bytes less live heap per connection under massif. Broker CPU is unchanged.
- **A connected session holds 900 bytes less.** Each session's outgoing buffer used to start at
  1024 bytes, whether or not the client was ever sent anything past its CONNACK. It now starts at
  128 bytes. A buffer that a busy flow grows keeps its size: the send thread swaps buffers with
  the session rather than freeing them. Measured on the bench with 500 000 idle MQTT 5
  connections: peak RSS fell from 2386 to 1958 MB (17.9%). A 100 000 message/s Point-To-Point
  run used 15% less memory at the same broker CPU, and no scenario got slower.
- **`xmq_scn` registers its sockets edge-triggered**, as the broker already did, and no longer
  re-arms each socket with an `epoll_ctl` after every read. The load generator costs 14% less CPU,
  all of it kernel time. Windows stays one-shot.
- **`xmq_scn` sends a keep-alive ping only when it has sent nothing else**, as MQTT intends. A
  session publishing once a second no longer pings on schedule as well: 50 000 such sessions sent
  202 455 pings in two minutes before, and none now. The keep-alive timer also stopped taking the
  session's lock, which had queued it behind the busiest session in the process.
- **A session waits on one timer event instead of four.** Waiting for a CONNECT that never came,
  the keep-alive, the session's own expiry and the expiry of the messages it holds were four events
  per session; they are now one, armed for whichever deadline comes first. A session also knows what
  it is waiting for - `Accepted`, `Authenticating`, `Active`, `Detached`, `Gone` - so the deadline
  follows from the state instead of being searched for. Message expiry deliberately sits outside
  that: when a queued message dies has nothing to do with what the session is doing.
- **A connected session costs about half of what it did.** The CONNECT packet's parameters are kept
  as three atomics and a pointer rather than the whole parsed object; the names a session shares
  with others - its account, its node - are interned and held once for all of them; a session points
  at its protocol instead of carrying three pointers copied out of it; and a mutex that guarded two
  bytes and a string that could be rebuilt on demand are gone. `sizeof(ClientSession)` went from
  1208 to 952 bytes, and a connection measured on the bench at 500 000 sessions from 4956 to about
  2665. At a million connections on AWS the broker's peak resident memory is 2521 Mb, against 4790
  recorded for 0.9.16.

### Removed

- **`min_keep_alive_seconds`.** It let a broker override what a client asked for, which MQTT gives
  it no standing to do: the only sanctioned way to impose a floor is the Server Keep Alive property
  of MQTT 5, and a v3 client cannot be told at all. A configuration that still carries the setting
  loads and runs; the key is ignored.

### Fixed

- **The CONNACK reported the client's own limits back to it as the server's.** The broker walked
  every integer property of a CONNECT and copied each into the CONNACK on the way past, so a client
  asking for a Receive Maximum of 10 was told the server accepts 10 - and throttled itself to ten
  messages in flight where 32768 were available. The same for Maximum Packet Size and Topic Alias
  Maximum. All three describe the server, and are now written in one place from its settings.
- **A repeated user property is no longer dropped.** MQTT 5 allows a name to appear more than once
  and its order is significant; the map the broker kept them in silently discarded all but the
  first.
- **`-D` never worked.** It collected the same word three times, so `-D connect receive-maximum 10`
  became the property `connect:connect=connect`, and then rejected the three arguments it had not
  consumed.
- **Properties asked for on MQTT 3 refuse the run** rather than being dropped in silence. A
  measurement that quietly sends none of what it was told to send is worse than no measurement.
- **Text set on a property declared to hold a number is refused.** It used to be accepted and
  written where a number belonged.
- **The rpm packages no longer declare the configuration templates and the systemd units as
  configuration files.** CPack marked everything installed to an absolute path `%config`, so rpm
  took ownership of files the broker and the operator write, where the .deb and the FreeBSD
  package claimed none. `xmq_extensions.conf.template` is also installed readable by root and its
  group only, like the server template beside it; every 0.9.16 package made it readable by all.
  Each package is now inspected as it is built, against the previous release's file list, and a
  package that would do either is not published.

### Measured

The set on AWS, one c5n.4xlarge for the broker and one for the load client, against the same set
measured on the same pair for 0.9.16. Interval medians, first and last row dropped:

| Scenario | 0.9.16 | 0.9.17 | |
|---|---|---|---|
| Fan-Out 250K, 5 minutes | 1909&micro;s | 1738&micro;s | -9.0% |
| Fan-In 50K | 217&micro;s | 212&micro;s | -2.3% |
| Point-To-Point 50K | 213&micro;s | 209&micro;s | -1.9% |
| Point-To-Point 30K, persistent | 188&micro;s | 186&micro;s | -1.1% |
| 500K connections | 311&micro;s | 283&micro;s | -9.0% |
| 1M connections | 350&micro;s | 307&micro;s | -12.3% |

**The client is not the same client.** 0.9.16 was measured with the 0.9.16 `xmq_scn`, and this
release changed that client too - edge-triggered sockets, a keep-alive ping only when something else
has not been sent, and the core pinning above. There is no way to divide the gain between the two
ends from these numbers, and no run separates them: what the table says is that the pair of them,
which is what a user has, does this work faster than the pair before it. The Fan-In row compares an
interval median against an average, because the 0.9.16 record for that scenario predates the median
being recorded; its intervals ran 215-218&micro;s, so the two are close enough to put side by side
and not close enough to argue about.

## 0.9.16 — 2026-09-10

Requires SPTK 5.6.10.

Two things: who is allowed to connect, and what the broker does when a great many of them arrive at
once. Accounts move out of a file and into a database, authentication becomes an extension like any
other, and the tables the broker keeps one entry per connection in stop rebuilding themselves as
they fill.

### Added

- **Accounts and groups live in a SQL database.** SQLite by default, beside the configuration;
  PostgreSQL or MySQL when the broker is pointed at one. Groups and membership come with them, and
  the Users screen of the configuration interface edits both. An existing `xmq_users.conf` is
  imported on the first start after the upgrade, so nothing has to be retyped.
- **Extensions, through a documented C interface.** An extension can authenticate a client,
  authorise a subscription or a publication, or observe what the broker does, and it declares which
  of those it means to do rather than being asked to guess. The header a third party builds against
  is the one XMQ's own `user-database` extension is built against; the Extensions screen lists what
  is loaded, what it declared and what it last refused. ABI 1.8 also hands an extension the address
  of the account database, so the interface and the authenticator cannot be pointed at two
  different stores.
- **`--set-password` sets an account's password from the command line**, reading it from standard
  input so it never appears in the process list or the shell history. A server whose administrator
  has no password yet serves its configuration interface on the loopback address only, which is
  right on a machine with a console and unusable without one: on a headless host it meant an SSH
  tunnel, and in a container it meant nothing worked, because a container's loopback is not the
  host's and a published port reaches no listener. The password that opens the interface could
  only be set through the interface.
- **The container image sets that password from `XMQ_ADMIN_PASSWORD`**, and refuses to start when
  it cannot, rather than bringing up a broker nobody can administer. With the variable unset the
  behaviour is unchanged: MQTT works and the interface answers inside the container only.
- **The scenario engine runs over TLS**, with `--encrypted` on `xmq_scn`, so the encrypted listener
  can be put under the same load as the plain one.

### Changed

- **Authentication goes through the extension interface.** The broker no longer has an
  authenticator of its own: `user-database` ships with it, enabled and required. A broker whose
  required authenticator fails to start serves its configuration interface and no MQTT at all,
  rather than admitting everybody.
- **The per-connection tables are sized once, from the file-descriptor limit.** There were three of
  them - two in the broker's session manager and one in the reactor's registration - and each
  rebuilt itself as it filled, on the client side as well as the server's. On a 16-vCPU AWS
  instance a million sessions now connect at a median of 346&micro;s against 612&micro;s, with every
  interval between 323 and 362&micro;s and none of the three periodic stalls left; half a million
  connect at 305&micro;s against 378&micro;s. A million sessions occupy 4.8 Gb.
- **The authentication queue is sized from the thread count** instead of a constant. At 8192 it
  turned away 6562 sessions of a 20000-session burst. Session writes on the connect path no longer
  block the authentication thread either, and the Redis storage no longer connects while holding
  its lookup mutex.
- **The read path no longer asks `FIONREAD` before every read.** At 250k messages a second that was
  112659 ioctls a second - more than the reads they sized, because a pass that finds nothing pays
  too. Both the broker and `xmq_scn` were changed.
- **A package carries templates, not live configuration files.** The broker writes
  `xmq_server.conf` and an extension's fragment from the templates beside them when it finds none,
  so installing a new version cannot write over settings that have been answered - including
  whether an extension is switched on. Removing a package leaves them, which also means a complete
  removal is now a manual one.
- **Release builds keep frame pointers**, so `perf` can unwind one without a debug build.

### Security

- **Passwords are stored as one-way verifiers.** The broker can check a password; nothing, the
  broker included, can read one back. The cluster secret moved to where a secret that is presented
  rather than verified belongs.
- **The SQLite account store is not readable by every account on the machine.** SQLite creates a
  file with whatever the umask allows, and this one holds a verifier per account; it is now 0640,
  like the configuration beside it.

### Fixed

- **A TLS session could stop delivering under load.** `SSL_read` returns one TLS record, and a
  short read was taken for a drained socket - so a session sent several messages at once stopped
  after the first. Under a 500-message test, 4 arrived.
- **An abruptly closed TLS connection broke the next one.** OpenSSL's error queue is per thread and
  was never cleared, so one connection's failure was reported against the next session the same
  broker thread served.
- **A reconnect's own teardown could erase the session it had just made**, and the shutdown path
  could destroy a session's queues while its threads still read them - silent on libstdc++, an
  illegal instruction on libc++.
- **The FreeBSD package named its extension at the build machine's path.** CPack does not stage
  through `DESTDIR`, so the configure-time prefix written into the installed configuration was a
  directory inside the build tree. The installed broker started, served its interface, and refused
  MQTT.
- **The FreeBSD service refused to start without a configuration file**, which is the state every
  fresh installation is in now that the package ships templates only.
- **An extension DLL is installed where the configuration says it is.** On Windows a DLL is a
  runtime artifact, so it had been landing in `bin` while the configuration named
  `lib/xmq-extensions`; the broker could not load its own authenticator and served no MQTT.
- **Saving an account or a membership tells the extensions to forget what they cached**, so a
  changed password takes effect at once instead of within a minute.

## 0.9.15 — 2026-08-30

Requires SPTK 5.6.9.

An installation-and-platforms release. Nothing changes in how the broker moves messages; almost everything here is about
where XMQ runs, who it runs as, and what it looks like on a machine nobody has configured yet.

### Added

- **FreeBSD is a supported platform.** XMQ builds with the base system's Clang, passes its test suite, and ships as a
  native `pkg(8)` package with an `rc.d` service. The package is self-contained — six files, 8 MB, no ports tree and no
  compiler needed on the target machine.
- **Log rotation, with retention.** The log is rotated daily and a week of archives is kept; `logs_to_keep` in the
  configuration sets the number, and zero or less keeps everything. Until now the log grew for as long as the broker ran,
  on every platform. Windows had no answer to this at all, since the usual external rotation tools are not there.

### Changed

- **The Windows installer no longer needs a network connection.** It is a bootstrapper carrying the Visual C++
  redistributable, rather than an MSI that downloaded one at install time.
- **The broker no longer puts itself into the background.** systemd and `rc.d` supervise it directly, which is what both
  expect. `--console` remains only on Windows, where it selects between service and console; `--terminal` is gone.
- **Each published package has a `.sha256` beside it**, generated when the package is copied to the download area.

### Security

- **Nothing ships with a password any more.** The administrator password is asked for at first start, and until it is
  set the web interface answers only on the loopback address, so an unconfigured broker cannot be adopted over the
  network. The cluster account's password is generated during installation instead of being a constant anyone could
  read in the documentation.
- **The service runs as its own unprivileged account.** The package creates `xmq` and gives it the configuration,
  certificate and log directories, mode 0750. Before this the broker ran as root, which a process listening on a
  network has no reason to do.

### Fixed

- **A subscription could be lost on reconnect.** When a client reconnected while its previous session was still being
  torn down, a write that failed on the old connection closed whichever connection the session was holding at that
  moment — which could be the new one, taking the subscription just made with it. The close now names the connection it
  belongs to.
- **A graceful disconnect could still publish the Last Will.** The disconnect was recorded after the socket closed, so
  the thread handling the close could get there first and treat it as a broken connection.
- **One silent connection could stop a listener accepting.** The TLS handshake ran on the accept thread, so a client
  that connected and then said nothing held the whole interface until it timed out.
- **Setup no longer offers a Redis nobody asked for**, and refuses a configuration naming a Redis that is not reachable
  rather than accepting it and failing at the next start.

## 0.9.14 — 2026-08-20

Requires SPTK 5.6.8.

### License

- **XMQ is now under the [Mozilla Public License 2.0](https://mozilla.org/MPL/2.0/)**, replacing GPL-2.0. Under the GPL,
  a product linking XMQ had to be released under the GPL too, which for a component embedded in appliances and
  industrial systems meant it was not used. The MPL's copyleft is per file: changes to XMQ's own sources stay open, a
  larger work combining them may carry its own terms.
- **SPTK 5.6.8 adds a linking exception** to its LGPL, so linking it — statically included — no longer brings the
  relinking obligation of LGPL section 6. SPTK itself remains LGPL. Its license text, which had never been distributed
  with the library although the LGPL requires it, is now in
  `COPYING.LGPL`.

Nothing about the running broker changes. If the GPL was why you could not use XMQ, that reason is gone.

### Fixed

- **Retained messages survive a restart.** They are held per topic and persisted, rather than kept on a subscription
  object. This also fixes a wildcard subscription receiving only some of the retained messages it matched, and `$SYS`
  retained values are correctly excluded from persistence.
- **`xmq_sub` can subscribe to wildcards.** It rejected `#` and `+` while validating its own arguments, before any
  packet was sent, so the shipped subscriber could not do the one thing a subscription is for.
- **The interface is built from the versions it was tested against.** `package-lock.json` was never copied into the
  build directory, so every build resolved dependencies afresh and could fail on a dependency nobody had edited. As a
  side effect the interface was rebuilt on every build of the project; it is now rebuilt only when it changes.

### Changed

- **Point-to-point latency roughly halved.** On 16 vCPU the broker's own share of the path fell from 64 to 30
  microseconds and the end-to-end figure from 296 to 227, using 11% less CPU. The batching round is now taken by the
  sending workers alone; the receiving side, which has no use for one, was waiting behind it.
- **`send_threads` and `receive_threads` configuration settings default to 3**, replacing 8. On 16 vCPU the old default
  was the worst measured point, 56% behind. The optimum tracks the inbound packet rate rather than the core count, so a
  value suiting one workload can be wrong for another — the setup documentation carries the measurements.
- **io_uring has been removed.** A complete socket pool built on it matched epoll to within oneper cent, and every
  tuning option either lost or had an epoll equivalent that performed identically. The event mechanism is 6% of the
  broker's system calls while thread handoffs are 67%, so there was nothing there to win. epoll remains, and liburing is
  no longer a build dependency.

### Added

- **A per-hop latency breakdown.** Set `XMQ_LATENCY_TRACE` and run an MQTT 5 scenario to see where time goes inside the
  broker: reactor to read, decode, handler, delivery, socket write. Every phase in the broker's own total is stamped by
  the broker, so it stays meaningful when the client's clock disagrees.
- **An official Docker image**, keeping configuration and stored state across container restarts.
- **An extension interface** — a C ABI for loading shared libraries that observe broker events, decide whether a client
  may connect, or decide what a connected client may publish and subscribe to. **Not stable, not announced, and subject
  to change without notice**; it is listed here for completeness, not as something to build against yet. See
  `extension/README.md`.
- **Topic permissions in the extension ABI (1.2).** An extension places a client in a group when it connects, and every
  permission after that is a property of the group and the topic — never of the individual client. The broker caches
  each answer under that pair, so clients in one group share it: measured at about 8 ns per message on a warm cache,
  scaling with cores rather than contending. Rules per client would make the cache key the client and cost a call into
  the extension on every message. A broker with no such extension loaded is unaffected — the check is a null pointer
  test.
- **`XMQ_ADD_EXTENSION`**, installed to `share/xmq/cmake`, builds an extension against the ABI headers and nothing else
  of the broker, whether the sources sit in this tree or in a repository of their own.
