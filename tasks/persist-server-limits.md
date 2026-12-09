# Brief: persist `server_limits` additions in the cluster store

## Context

XMQ is an MQTT 5 broker in `/home/alexeyp/workspace/xmq_public`, branch `1.2.2`, built in place
(`cmake .; make -j8`). Three earlier tasks added five fields to `ServerLimits`
(`xmq.wsdl`, complex type `ServerLimits` at `xmq.wsdl:113`):

- `global_max_clients`, `global_max_connections`, `persistent_client_expiration` (process-wide
  client and connection limits, `tasks/process-limits.md`);
- `memory_limit` (broker-wide ceiling on queued message bytes, `tasks/memory-limit.md`);
- `max_keepalive` (Server Keep Alive, `tasks/max-keepalive.md`).

Only `memory_limit` was carried into the cluster store — the table that holds a node's
configuration when it lives in a database rather than in `xmq_server.conf`. The other four are read
from the configuration file and from the built-in defaults, but they are never written to the node
row and never read back from it. On a database-backed broker a value set through the interface is
therefore lost at the next start, silently: the row has no column for it, so nothing fails and
nothing complains.

**The task is to make those four fields survive the same round trip `memory_limit` already does.**
Do not add new settings, change their meaning, or touch their validation: they exist and work. Only
the storage path is missing.

## Verified facts (read before changing anything)

Every place below is shown by `memory_limit`, which is the pattern to copy:

- `server/Settings/ClusterStore.h:118` — `std::optional<int64_t> m_memoryLimit;` in
  `ClusterStore::Node`. The four new fields are all integers; use `std::optional<int64_t>` for each
  so that "the row has no opinion" stays distinguishable from zero, which is what every one of
  these settings means as "off".
- `server/Settings/ClusterStore.cpp`:
  - `:36` — the select column list (`nodeColumns`);
  - `:92` — `readNode()`, which copies a column into the node when it is not null;
  - `:146-147` — `bindQueueLimits()`, which binds the node field into the query parameter;
  - `:301` — the `CREATE TABLE` text in `createSchema()`;
  - `:351` — the `ALTER TABLE ... ADD COLUMN` list, which is what upgrades an existing database.
    A column that is only in `CREATE TABLE` reaches new databases and never existing ones;
  - `:459` and `:469` — the column list and the value list of `insertNode()`;
  - `:511` — the assignment list of `updateNode()`.
- `server/Settings/Settings.cpp`:
  - `:1339` — reading the row into `m_server_limits` when the configuration is loaded;
  - `:1480` — `updateClusterNode()`: when the caller left the field unset, take the current
    in-memory value, so a partial update from an older tool cannot blank it;
  - `:1548` — writing `m_server_limits` into a fresh row;
  - `:2015` — `sanitize()`: a missing value becomes the setting's default;
  - `:2521` — the merge that keeps the file's values where the row has none;
  - `:2597` — the row built from the settings when the persistence is being written;
  - `:3914` — the same for the control API's save path.

All four new fields are non-null after `sanitize()`, so the `isNull() ? 0 :` guards around
`memory_limit` are there for rows written before the field existed; keep that shape.

## What to build

1. **`ClusterStore::Node`** (`server/Settings/ClusterStore.h`): four `std::optional<int64_t>`
   members, beside `m_memoryLimit`, named to match the existing style —
   `m_globalMaxClients`, `m_globalMaxConnections`, `m_persistentClientExpiration`, `m_maxKeepAlive`.
2. **Columns**, all `int` (the values are at most 65535 and usually 0), nullable and with no
   default, matching the neighbouring `limits_*` columns:
   `limits_global_max_clients`, `limits_global_max_connections`,
   `limits_persistent_client_expiration`, `limits_max_keepalive`. Add them to `nodeColumns`, to
   `readNode()`, to `bindQueueLimits()`, to the `CREATE TABLE` text, **and to the `ALTER TABLE`
   list** — the last one is what upgrades a database that already exists.
3. **`insertNode()` and `updateNode()`**: add the four columns to the column list, the parameter
   list and the `SET` list respectively.
4. **`Settings.cpp`**: the four fields in all seven places listed above, in the same shape as
   `memory_limit`. `updateClusterNode()` must keep a value the caller did not supply, and
   `sanitize()` must leave the settings' own default in place when the row is null.
5. **Tests** (`test/SettingsTests/ClusterStoreTests.cpp`): extend the existing cases rather than
   adding new ones where that is enough.
   - `sampleNode()` (`:126`): set the four fields to distinct non-zero values.
   - `aNodeRowKeepsEverySetting` (`:166`): assert they come back, and that editing one and calling
     `updateNode()` writes it back while a field left alone keeps its value.
   - `aRowSurvivesBeingReadAndWrittenBackUnchanged` (`:233`): the four fields must survive the round
     trip unchanged; this case is what catches a column added to `CREATE TABLE` but forgotten in
     `insertNode()`/`updateNode()`, which is the failure this task is most likely to produce.

## Build, test, check

```bash
cd /home/alexeyp/workspace/xmq_public
cmake . && make -j8 xmq_unit_tests xmq_server
./test/xmq_unit_tests --gtest_filter='XMQ_ClusterStoreTests.*'
./xmq_server --check-config -c xmq_server.conf
```

The cluster-store tests need the database servers the other suites use; if one is unreachable,
report that case as unverified with the error, never as passed.

## Must not happen

- Do not add a default to any of the new columns: a default would overwrite, at the next schema
  touch, the value an installed node already has in its file — the same reason the neighbouring
  `queue_*` columns are nullable and defaultless.
- Do not touch `service/CServerLimits.*`, `service/CXmqWSDL.cpp` or `xmq.wsdl`: no schema of the
  configuration type changes here.
- Do not change the settings' semantics, their validation, or their documentation.
- Do not reformat files you touch, do not commit, do not push, do not run the load-test stand.
- Do not create files in `Testing/`, `tasks/` or `reports/`.

## Acceptance criteria

Each item names the command and the observable result; paste the command and its output. A check
that could not be run is reported as unverified with the reason, never as passed.

1. `cmake . && make -j8 xmq_unit_tests xmq_server` exits 0; paste the last build line and
   `git diff --stat`.
2. `grep -n "limits_max_keepalive" server/Settings/ClusterStore.cpp` prints a line from each of the
   seven places it must appear — `nodeColumns`, `readNode`, `bindQueueLimits`, `CREATE TABLE`,
   the `ALTER TABLE` list, `insertNode`, `updateNode`. Paste the grep with all seven line numbers,
   and the same for the other three columns (a single grep with all four names is fine).
3. `./test/xmq_unit_tests --gtest_filter='XMQ_ClusterStoreTests.*'` reports `[  PASSED  ]` with the
   extended `aNodeRowKeepsEverySetting` and `aRowSurvivesBeingReadAndWrittenBackUnchanged` named;
   paste the summary block.
4. The new fields are observable through the round trip and not only through the in-memory object:
   paste the test lines that assert them after `store.node(nodeId)` and after `insertNode` /
   `updateNode`, and the `[  PASSED  ]` line.
5. `./xmq_server --check-config -c xmq_server.conf` exits 0 and prints `is valid`; paste it. The new
   columns must change nothing about configuration checking.
6. `./test/xmq_unit_tests --gtest_filter='XMQ_ServerKeepAliveTests.*:XMQ_ConnectionLimitsTests.*:XMQ_BrokerMemoryTests.*:XMQ_ConnectAckPropertiesTests.*'`
   still passes; paste the summary lines. These are the suites of the three tasks whose settings
   this one persists.
7. `git status --short` shows only `ClusterStore.{h,cpp}`, `Settings.cpp` and
   `test/SettingsTests/ClusterStoreTests.cpp` as modified; paste it.
