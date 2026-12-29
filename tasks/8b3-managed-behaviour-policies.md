# Managed behaviour policies (HiveMQ gap 8b3)

## Where to work

You are working in the git worktree `~/workspace/xmq.8b3` on branch
`task/8b3-behaviour-policies`, based on branch `1.2.4` at commit `6c87720`.
Work only in this tree. Do not touch `~/workspace/xmq_public`, other worktrees,
`~/workspace/sptk5`, `~/workspace/xmq_web_site`, or any other host. Read `AGENTS.md`
in the worktree first.

Do not run `make install`: the installed binaries under `~/.local/bin` are used by a
live broker. Build targets only (`make -j8 xmq_server xmq_unit_tests`). Do not restart
any running broker. Run every test through `~/.local/bin/xmq-tests-locked <command>`.
Do not create or modify files under `Testing/`, `tasks/` or `reports/`. Never push.

## Goal

Behaviour policies (duplicate-publish handling from 8b1 and per-client publish rate
limit from 8b2) become managed, persistent, cluster-consistent policies in the shared
configuration database, with a Control API operation, an audit trail, a web screen and
cluster-wide reload — the same pattern as the managed ingress schema policies of 8a
(`server/Settings/SchemaPolicyStore.{h,cpp}`, `server/SchemaPolicyLoading.{h,cpp}`,
`ControlService::SchemaPolicyControl`, `gui-react/src/screen/PoliciesScreen.jsx`).

Out of scope: per-topic policy scoping, multiple policies of one kind applying at once,
transformation scripts (8c), Sparkplug (item 9), Protobuf.

## Verified starting point in this tree (do not rediscover)

- `Settings`: `settings->m_server_limits.m_allow_duplicate_messages` (DefaultNode bool),
  `m_duplicate_action` (`log` | `silent`), `m_publish_rate_limit` (int, 0 = off),
  `m_publish_rate_action` (`log` | `silent` | `disconnect`). Parsed and validated in
  `server/Settings/Settings.cpp`, described in `xmq.wsdl` under `ServerLimits`.
- Publish path in `server/ClientSession/ClientSession.cpp`:
  - duplicate detection/action at ~lines 1940-1995: `isRetransmittedPublish`,
    `isClusterSession()`, `statistics->registerDuplicatePublish()`, logs via
    `server().logMessage(LogSubject::Publish, LogPriority::Info, ...)`.
  - rate limit at ~lines 2060-2130: `!isClusterSession() && bridgeOrigin().empty()`,
    `TokenBucket` member `m_rateBucket` (`server/ClientSession/TokenBucket.{h,cpp}`),
    `statistics->registerRateLimitExceeded()`, actions `log`/`silent`/`disconnect`
    (disconnect sends MQTT 5 DISCONNECT `ReasonCode::QuotaExceeded`, sets hangup and
    calls `server().closeSession(shared(), false, disconnectConnection)` then throws
    `SessionClosedInHandler`).
- Counters: `SystemStatistics::getValue(BrokerMessagesDuplicate)` and
  `SystemStatistics::getValue(BrokerMessagesRateLimited)` (enum in
  `server/SystemStatistics.h`); `$SYS/broker/messages/publish/duplicates`,
  `$SYS/broker/messages/publish/rate_limited`, Prometheus `xmq_broker_publish_duplicate_total`
  and `xmq_broker_publish_rate_limited_total`, OTLP and statistics report already exist and
  must keep their shape.
- 8a pattern for the store: `SchemaPolicyStore` takes
  `std::shared_ptr<sptk::DatabaseConnectionPool>` obtained from `settings->accountsPool()`,
  has `createSchema()`, `list()`, `find()`, `insert()`, `update()`, `setEnabled()`,
  `remove()`. `Server::reloadSchemaPolicies(bool importFileOnce = false)` loads it into a
  `std::shared_ptr<const ...>` snapshot held by the server (`Server.h` ~line 153, marker
  `m_publishSchemaPolicies`); the publish path only reads the snapshot, never the database.
- 8a Control API pattern: `ControlService::SchemaPolicyControl` in
  `server/ControlService.cpp` (~line 1482):
  `authenticate(authentication, caller, permissions); requirePermission(caller, permissions,
  "<Operation>", admin_permissions::edit_config, authentication); auditPrepare();` on
  mutating actions, prospective validation before writing, local reload via
  `liveServer->reloadSchemaPolicies()`, then
  `auditEvent(caller.m_username, "<prefix>." + action, auditTarget, authentication);`.
  The operation name must be added to `permissionCheckedOperations()` in
  `server/ControlService.cpp` (~line 995). `xmq.wsdl` has the operation, messages and
  binding entries; `make` regenerates the `service/` stubs with `wsdl2cxx`. There is an
  OpenAPI drift test in `test/ControlServiceTests/ControlServiceTests.cpp` (search for the
  operation count / path assertion) that must be updated for the new operation.
- 8a UI pattern: `gui-react/src/screen/PoliciesScreen.jsx` (Ingress Policies page),
  route in `gui-react/src/App.js` (`/policies`, `RequirePermission permission={EDIT_CONFIG}`),
  menu title in `gui-react/src/components/MainMenu.jsx` (`configurationItems`) and
  permission in `pathPermissions`; API calls via
  `ControlAPI.asyncMakeAPICall("SchemaPolicyControl", {...})`.
- Cluster broadcasts: `server/Cluster/ClusterTopics.h` (`enum class Command`, e.g.
  `AccountsChanged`, `PskKeysChanged`), `server/Cluster/ClusterTopics.cpp` (topic string and
  maps), `Cluster::notifyPskKeysChanged` / `notifyAllNodes(Command)`,
  `Cluster::handleCommand` switch in `server/Cluster/Cluster.cpp` (~line 3033) where a
  command is an invitation to reload from shared state rather than a payload change.

## What to build

### 1. Shared store `server/Settings/BehaviourPolicyStore.{h,cpp}`

In the shared configuration database (same pool as `SchemaPolicyStore`), table
`xmq_behaviour_policy`:

- `id` integer primary key (serial/autoincrement),
- `name` text not null, unique,
- `enabled` boolean not null default true,
- `kind` text not null: `duplicate` or `publish_rate`,
- `action` text not null,
- `limit_per_second` integer not null default 0.

Validation (store and Control API agree):

- `kind = duplicate`: action is `allow` | `log` | `silent`; `limit_per_second` must be 0.
  `allow` accepts the duplicate (counted as always), `log` refuses it and writes the
  existing Info line, `silent` refuses it without the line. This overrides
  `allow_duplicate_messages` + `duplicate_action`.
- `kind = publish_rate`: action is `log` | `silent` | `disconnect`; `limit_per_second`
  must be 1 .. 2147483647. It overrides `publish_rate_limit` + `publish_rate_action`.
- At most one **enabled** policy per kind. Creating, updating or enabling a second enabled
  policy of the same kind is refused with a message naming the kind
  (`"An enabled publish_rate behaviour policy already exists"`).
- Names are unique; empty names, unknown kinds/actions and out-of-range limits are
  refused with a message naming the field.

Methods mirroring `SchemaPolicyStore`: `createSchema()`, `list()`, `find(id)`,
`findEnabled(kind)`, `nameTaken(name, exceptId)`, `insert(row)` (returns new id),
`update(row)`, `setEnabled(id, bool)`, `remove(id)`; `Row` struct with the columns above;
static `kindName/kindFromName`, `actionName/actionFromName` helpers.

### 2. Effective policy snapshot and enforcement

Add a small immutable snapshot type (for example `server/BehaviourPolicies.{h,cpp}`, or
inside `BehaviourPolicyStore.h`; pick one and keep it simple) holding the effective values
for both kinds:
`duplicateAction` (`allow` | `log` | `silent`) and `publishRateLimit` (0 = off) /
`publishRateAction` (`log` | `silent` | `disconnect`), plus the source row ids/names for
counters.

`Server` holds `std::shared_ptr<const BehaviourPolicies>` with an accessor
`behaviourPolicies()`, and `Server::reloadBehaviourPolicies()` that reads the store from
`settings->accountsPool()` when a pool exists:

- Store readable and an enabled row of a kind exists: that row's action (and limit for
  `publish_rate`) governs that kind on every node.
- No pool, or no enabled row of that kind: fall back to the `server_limits` keys exactly
  as today (`allow_duplicate_messages` + `duplicate_action`; `publish_rate_limit` +
  `publish_rate_action`). Existing configurations and tests that set only `server_limits`
  must behave as before.
- Store unreadable (exception): log a Warning naming the error and fall back to
  `server_limits`; do not take the publish path down.
- Call `reloadBehaviourPolicies()` once during server construction (next to
  `reloadSchemaPolicies(true)` in `server/Server.cpp`, ~line 491).

Publish path (`ClientSession.cpp`): read only the snapshot from the server — never the
store or database. Duplicate block: map `allow` → accept (already the default when
`allow_duplicate_messages` is on; ensure the counter still increments and no refusal), and
`log`/`silent` → refuse as today. Keep `!isClusterSession()` exemption. Rate limit block:
when the effective limit > 0 adjust `m_rateBucket` as today, count refusals and select the
action from the snapshot; keep `!isClusterSession() && bridgeOrigin().empty()` exemption
and the disconnect semantics unchanged. The per-session bucket stays per session and
resets on CONNECT; it is not shared across nodes.

### 3. Control API: `BehaviourPolicyControl`

Add to `xmq.wsdl` (operation, request/response messages, binding and portType entries, in
the same style as `SchemaPolicyControl`):

- `action`: `list` | `get` | `create` | `update` | `delete` | `set_enabled`
- `id` (int, optional), `name` (string, optional), `enabled` (bool, optional),
  `kind` (string, optional), `action` — name the action element `policy_action` so it does
  not collide with the operation's `action` selector (as in `SchemaPolicyControl`),
  `limit_per_second` (int, optional).
- Response: `result` (Result), `message` (string, optional), repeated `list` of
  `BehaviourPolicy`: `id`, `name`, `enabled`, `kind`, `policy_action`, `limit_per_second`,
  `triggered` (int).

`triggered` is the node-local live count since broker start for the enabled policy of
that kind, read from `SystemStatistics::getValue(BrokerMessagesDuplicate)` for `duplicate`
and `getValue(BrokerMessagesRateLimited)` for `publish_rate`; it is 0 for a disabled
policy or when no live server is attached.

`ControlService::BehaviourPolicyControl` follows `SchemaPolicyControl` exactly:
`authenticate`, `requirePermission(..., admin_permissions::edit_config, ...)`,
`auditPrepare()` on mutating actions, permission/audit contract (operation-level refusals
return `result.success = false` with a descriptive `description`; unexpected failures
follow the throwing contract), `edit_config` permission, audit events
`behaviour_policy.create|update|delete|set_enabled` naming the policy, validation as in
section 1, local reload `liveServer->reloadBehaviourPolicies()` after any mutation, and
the response list rebuilt from the store with live counters. If no configuration database
is configured, refuse mutations and list with a clear message ("Behaviour policies need a
configuration database"), like the managed schema policies.

### 4. Cluster-wide reload

When a policy is mutated through any node, the other nodes must apply it without a
restart. Add a cluster command `BehaviourPoliciesChanged` (topic
`$CLUSTER/request/behaviour_policies_changed`) following `PskKeysChanged`: enum in
`ClusterTopics.h`, topic constant and map entries in `ClusterTopics.cpp`,
`Cluster::notifyBehaviourPoliciesChanged()` calling `notifyAllNodes(...)`, and a case in
the `handleCommand` switch in `Cluster.cpp` that calls
`m_server->reloadBehaviourPolicies()`. In `ControlService::BehaviourPolicyControl`, after
a successful local reload and when the node is in a cluster, broadcast the command. The
receiver re-reads the shared store itself; no policy payload travels in the message.

### 5. Web interface

New screen `gui-react/src/screen/BehaviourPoliciesScreen.jsx` (model on
`PoliciesScreen.jsx`): table with name, kind, action, limit, enabled, triggered; create
and edit dialog with name, kind (`duplicate` / `publish_rate`), action narrowed by kind,
numeric limit shown only for `publish_rate` (min 1, max 2147483647), enabled checkbox;
delete with confirmation; enable/disable toggle; refresh after save; server refusals shown
verbatim. Add route `/behaviour-policies` in `App.js` (permission `EDIT_CONFIG`), menu
entry "Behaviour Policies" under Configuration in `MainMenu.jsx` (`configurationItems`
and `pathPermissions`), and a small Vitest/React test like the existing screen tests.

### 6. Documentation and changelog

- `doc/HiveMQGapPlan.md`: in item 8 add a `**Delivered (date, on the 1.2.4 tree), item
  8b3:**` paragraph after the existing 8b1/8b2 delivered paragraphs, saying the
  behaviour policies are managed in `xmq_behaviour_policy` in the shared configuration
  database, the Control API operation, UI, audit and cluster broadcast, the server_limits
  fallback, and what stays open (per-topic scoping, 8c).
- `doc/DataIntegration.md`: short section describing managed behaviour policies and the
  fallback to `server_limits`.
- `CHANGELOG.md`: entry under the 1.2.4 release, matching the style of the 8a/8b1/8b2
  entries.
- Comments in `xmq.wsdl` for the new operation, and a note on `ServerLimits`
  `duplicate_action` / `publish_rate_*` that a managed behaviour policy of that kind
  overrides them.
- `xmq_web_site` is a different repository and outside this tree: do not edit it.

### 7. Tests

- Server tests (new file under `test/ServerTests/`, e.g. `BehaviourPolicyTests.cpp`):
  store round-trip and validation refusals (duplicate name, bad kind/action, limit range,
  second enabled of same kind); fallback to `server_limits` when no database is configured;
  duplicate policy actions `allow` / `log` / `silent` override `server_limits` on the
  publish path; `publish_rate` policy limit and `disconnect` override `server_limits`;
  `Server::reloadBehaviourPolicies()` picks up a changed row without restart; disabled
  policy falls back to `server_limits`; unreadable store falls back with a warning.
- Control service tests: list/get/create/update/delete/set_enabled round-trip through
  `BehaviourPolicyControl`, audit records for each mutation, refusal for a non-admin
  account (missing `edit_config`), refusal without a configuration database, live
  `triggered` count from a real publish if the existing test harness supports it (otherwise
  assert the response field is present), update the OpenAPI drift test expectation and
  `permissionCheckedOperations`.
- Cluster test: `BehaviourPoliciesChanged` receiver calls reload / a two-node cluster
  applies a policy created on the other node (if the existing two-node test harness allows
  it; otherwise cover the command routing and reload path).
- GUI test for the new screen (render, kind changes action options and shows limit, save
  calls the right operation).
- `cmake .` then `make -j8 xmq_server xmq_unit_tests` must succeed in the worktree, and
  the new and affected tests must pass under `~/.local/bin/xmq-tests-locked`.

## What must not happen

- No `make install`, no broker restart, no change to `~/workspace/xmq_public`,
  `~/workspace/sptk5`, `~/workspace/xmq_web_site`, other worktrees or other hosts.
- No push; commit on `task/8b3-behaviour-policies` as work completes. Do not `git clean -fd`.
- Do not break the legacy `server_limits` behaviour or the existing metrics/SYS names,
  Prometheus/OTLP output.
- Do not touch files under `Testing/`, `tasks/`, `reports/`.
- Do not run tests without `~/.local/bin/xmq-tests-locked`.

## Acceptance criteria

1. `cmake . && make -j8 xmq_server xmq_unit_tests` in `~/workspace/xmq.8b3` exits 0.
   Paste the last lines of the build and both exit codes.
2. `~/.local/bin/xmq-tests-locked ./test/xmq_unit_tests --gtest_filter='BehaviourPolicy*'`
   exits 0 and its summary line shows at least the new store, publish-path, fallback and
   reload cases running (paste the summary line).
3. `~/.local/bin/xmq-tests-locked ./test/xmq_unit_tests --gtest_filter='XMQ_ControlServiceTests.*:XMQ_AuditLogTests.*'`
   exits 0 with the new `BehaviourPolicyControl` tests included (paste the summary line).
4. `~/.local/bin/xmq-tests-locked ./test/xmq_unit_tests --gtest_filter='DuplicateMessageControlTests*:RateLimitControlTests*'`
   still exits 0 (legacy `server_limits` behaviour unchanged; paste the summary line).
5. `cd gui-react && CI=true npm test -- --watchAll=false` exits 0 and includes the new
   screen test (paste the summary line).
6. `git -C ~/workspace/xmq.8b3 diff 1.2.4..HEAD --name-only` lists the new store, snapshot,
   ControlService/xmq.wsdl changes, the UI screen/route/menu changes, tests, docs and
   CHANGELOG; paste the output.
7. `git -C ~/workspace/xmq.8b3 status --porcelain` is clean (paste it).
8. A short report names: the table/columns added, the override rules, the fallback rule,
   the operation and its audit event names, the cluster command name and where it is
   called, and any acceptance criterion not verified with its reason — never report an
   unverified criterion as passed.
