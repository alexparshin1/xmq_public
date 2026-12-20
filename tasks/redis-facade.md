# Brief: a facade for every Redis operation — 1.2.4, item 0

Priority: **first item of 1.2.4**. It is the gate for the rest of the release: the storage-backend
plan in `doc/persistence/StorageBackends.md` makes "the interface, with Redis behind it, and no
behaviour change" its first stage and names `getRedis()` as the leak to remove before anything else
can be built on top. Until this brief is done, no backend abstraction can be reviewed, because every
review would be an argument about connections rather than about records.

This brief is **not** the `StorageBackend` interface. It is the Redis facade that the interface will
later sit on. The `StorageBackend`, SQLite and PostgreSQL stages stay where `StorageBackends.md`
puts them; do not start them here.

It is item 0 of the 1.2.4 task list in `doc/Tasks-1.2.4.md`.

## Context — verified facts, read before changing anything

### There is no facade today

`RedisStorage` (`storage/RedisStorage.h:34-100`) is a connection pool and nothing else: `connect`,
`disconnect`, `waitForWrites`, `host`, `server`, `getRedis`, `sessionMessagesHash`. It has no method
that performs a Redis operation. Every caller takes the raw `sptk::SRedisConnect` and issues SPTK
calls itself.

There are **six** ways a caller reaches Redis today:

| Source | Where it is created | Who uses it |
|---|---|---|
| **Pool** | `RedisStorage::m_sharedConnections`, round-robin, `m_nextSharedConnection` (`storage/RedisStorage.cpp:94-104`); async error handler on every connection (`:106-125`) | `PersistentClientSession`/`PersistentObject`, `Server::lookUpSessionThen`, `ControlService::GetStatistics` |
| **Storage single** | `Storage::m_redis` (`storage/Storage.h:152`), re-created in `Storage::connect` (`storage/Storage.cpp:90-94`) | `ClientSessionManager::load`, `RetainedMessages::load/store`, `Server` membership check, `Cluster` |
| **RedisConnection copy** | `RedisConnection::m_redis` (`storage/RedisConnection.h:79`), built from `redis->toString()` in `initialize` (`storage/RedisConnection.cpp:41-49`) | `StorageConnection::getCurrentTime` |
| **Coordinator owned** | `Coordinator::m_redis` (`server/Cluster/Coordinator.h:309`), URL in `m_redisUrl` (`:294`) | 16 Lua scripts, membership |
| **RetainedSync owned** | `RetainedSync::m_redis` (`server/Cluster/RetainedSync.h:159`) | `CommitScript` |
| **ReliableMessageStore owned** | `ReliableMessageStore::m_redis` (`server/ReliableMessageStore.h:121`) | `SCRIPT LOAD`/`EVALSHA`/`WAITAOF` |
| **Local** | 25 `RedisConnect` constructions in production (27 including `utilities/ClusterTestRunner.cpp`): 14 in `server/ControlService.cpp`, 6 in `server/Cluster/Cluster.cpp`, 2 in `storage/RedisStorage.cpp`, and one each in `Storage.cpp`, `RedisConnection.cpp`, `ServerNode.cpp` | probes by arbitrary URI, AOF admin, cluster snapshots |

### The leak, measured

`getRedis()` has **35 call sites across 13 files**:

| File | Calls | Stage |
|---|---:|---:|
| `server/Cluster/Cluster.cpp` | 9 | 2 |
| `server/MessageDelivery.cpp` | 6 | 1 |
| `server/ClientSession/PersistentClientSession.cpp` | 5 | 1 |
| `server/Server.cpp` | 4 | 0 |
| `server/Subscription/RetainedMessages.cpp` | 2 | 1 |
| `server/Cluster/ServerNodes.cpp` | 2 | 2 |
| `storage/Storage.h` | 1 | 0 |
| `storage/RedisStorage.h` / `.cpp` | 2 | 0 (internal) |
| `storage/RedisConnection.h` | 1 | 0 |
| `storage/PersistentObject.h` | 1 | 1 |
| `server/ControlService.cpp` | 1 | 3 |
| `server/ClientSession/ClientSessionManager.cpp` | 1 | 1 |

`PersistentObject::getRedis()` (`storage/PersistentObject.h:505-508`) is the second door: derived
classes take the connection from it.

### Commands and scripts

- **19 Lua texts**: 16 in `Coordinator`, 1 `CommitScript` in `RetainedSync`, 1 in
  `common/StorageIdentity.h`, 1 commit script in `ReliableMessageStore`. All run through `EVAL` or
  `EVALSHA`. There is **no `MULTI`/`EXEC`/`WATCH` anywhere** in the broker; Lua is the only
  atomicity primitive.
- Raw commands outside Lua: `CONFIG GET/SET/REWRITE`, `INFO memory/replication`, `DBSIZE`,
  `WAITAOF`, `TIME`, `GET`, `ZCARD`, `ZSCORE`, `HGET`, `HLEN`.
- Everything else goes through SPTK convenience methods (`setValue*`, `getValue*`, `getHashValues*`,
  `setHashValue*`, `deleteHashKeys*`, `addSetMembers*`, `deleteSetMembers*`, `deleteKeys*`).

### Ordering invariants that the facade must not lose

1. **Delivery `HDEL` must not overtake its `HSET`.** `MessageDelivery::PendingWrite` stores the
   delivery connection for exactly this reason (`server/MessageDelivery.h:244-246`;
   `server/MessageDelivery.cpp:292-306`, `559-561`). Per-connection order is the only thing closing
   that race.
2. **A session's writes stay on one connection.** `PersistentClientSession.cpp:233-236` says so;
   `initSession` pins `m_redisConnection` (`:180`).
3. **`ReliableMessageStore` is serialised.** One worker thread, one connection, `SCRIPT LOAD` then
   `EVALSHA`, retry only on `NOSCRIPT`, `WAITAOF 1 0 5000` on the same connection
   (`server/ReliableMessageStore.cpp:482,496,505,517`).
4. **`Coordinator` discards its connection on exception** so a half-read pipeline cannot poison the
   next tick; it records `started` before the call.

### Credentials invariant

`redisConnectionUrl()` (`common/RedisCredentials.h:53-71`) decodes a configured URI once and must
never be applied to a URL that already came out of a live connection (`:51-52`). Every current call
site respects this. The facade must make the distinction hard to get wrong, not merely documented.

### Outside this brief

- `persistence/src/RedisWriter.*` — a separate project (`xmq_persistence_bench`) not compiled into
  the broker (`persistence/CMakeLists.txt:3-6`). Leave it alone.
- `utilities/ClusterTestRunner` — deliberately issues arbitrary commands. Give it a documented
  escape hatch, do not convert it.
- `test/` — 20 files mention `RedisConnect`, `getRedis()` or `RedisStorage` directly. They are updated only as far as compilation
  requires and only to preserve what they assert; no test is rewritten to "fit the facade".

## Decisions taken — do not revisit

1. **One facade class: `RedisStorage`.** Its public methods are the only way `server/`, `common/`,
   `client/` and `utilities/` touch Redis. No header outside `storage/` includes
   `<sptk5/net/RedisConnect.h>` for a connection, and no `.cpp` outside `storage/` constructs one.
2. **Connections become opaque lanes.** `storage/RedisLane.h` defines a move-only handle around
   `sptk::SRedisConnect` with no public data methods; only `RedisStorage` can issue commands on it.
   Callers hold `SRedisLane` (`shared_ptr`) when they need affinity, which preserves the "one
   connection per session / per cluster object" invariant.
3. **Keys move to one place.** `storage/RedisKeys.h` holds every key builder, including the
   namespace rule that `Storage::sessionNamespace()` owns today. `RedisStorage::sessionMessagesHash`
   stays as a thin wrapper for compatibility during the migration and is removed at the end.
4. **Lua text moves to one place.** `storage/RedisScripts.h/.cpp` is the catalog: `enum class
   RedisScript`, the body, the key count. No Lua string literal may remain outside `storage/`.
5. **`Storage` stops owning a connection.** Its clock and `clearNodeState` delegate to
   `RedisStorage`; `RedisConnection` is reduced to the `StorageConnection` adapter or removed.
   `Storage` keeps only what it means: `isPersistent()`, `sessionNamespace()`, `server()`, and the
   clock facade for code that already holds a `Storage`.
6. **Dedicated lanes are per object.** `Coordinator`, `RetainedSync` and `ReliableMessageStore` each
   obtain one dedicated lane from `RedisStorage` in their constructor and keep it for life. They do
   not round-robin: they are serialised writers, and the pool would break invariant 3 above.
7. **`ControlService` gets the facade injected.** It receives `SRedisStorage` and never builds a
   connection. URI-scoped operations (`probe`, snapshot, AOF) become facade methods that open a
   dedicated lane at that URI and close it on return.
8. **No behaviour change.** Same commands, same order, same timeouts, same scripts, same error
   classification, same connection count, same `clean_start` semantics. The published bench number
   must not move beyond run-to-run spread.
9. **Cluster semantics stay on the server side.** `RedisStorage` does not include
   `Coordinator::Snapshot`. The four cluster registry operations move to a small
   `server/Cluster/ClusterRegistry` that holds a lane and calls facade primitives. This keeps
   `storage/` free of `server/` types and is the `ClusterRegistry` that `StorageBackends.md:93-98`
   already plans.

## What to build

### The shape

```cpp
// storage/RedisLane.h
namespace xmq {

class RedisStorage;

class XMQ_EXPORT RedisLane final
{
public:
    RedisLane(RedisLane&&) noexcept;
    RedisLane& operator=(RedisLane&&) noexcept;
    ~RedisLane();
    RedisLane(const RedisLane&) = delete;
    RedisLane& operator=(const RedisLane&) = delete;

private:
    friend class RedisStorage;
    RedisLane(sptk::SRedisConnect connection, bool ownsConnection);
    sptk::SRedisConnect m_connection;
    bool                m_ownsConnection;
};

using SRedisLane = std::shared_ptr<RedisLane>;

} // namespace xmq
```

```cpp
// storage/RedisKeys.h — every builder takes the session namespace explicitly.
namespace xmq::redis {
std::string session(std::string_view ns, std::string_view clientId);
std::string sessionMessages(std::string_view ns, std::string_view clientId);
std::string sessionQos2(std::string_view ns, std::string_view clientId);
std::string sessionOwner(std::string_view ns, std::string_view clientId);
std::string nodeSessions(std::string_view ns, std::string_view nodeName);
std::string nodeRetained(std::string_view ns, std::string_view nodeName);
std::string nodeRecord(std::string_view nodeName);
std::string clusterMembers();      // and the rest of the cluster keys, fixed names
std::string clusterNames();
std::string clusterNode(std::string_view nodeId);
std::string clusterAlive(std::string_view nodeId);
std::string clusterCoordinator();
std::string clusterAdopt(std::string_view nodeId);
std::string clusterRecovery();
std::string clusterRevoked();
std::string clusterTerm();
std::string retainedRevision(std::string_view shard);
std::string retained(std::string_view shard);
} // namespace xmq::redis
```

```cpp
// storage/RedisScripts.h
namespace xmq {

enum class RedisScript
{
    Join, Leave, Members, Snapshot, ClaimSession, ReleaseOwnership, ClaimOrphan,
    HandOver, Status, Acquire, Renew, Requeue, Distribute, TakeAdopted, AdmitAbsent,
    RemoveOffline, RetainedCommit, StorageIdentity, ReliableCommit
};

struct RedisScriptDefinition
{
    std::string_view body;
    int              keyCount;
};

[[nodiscard]] const RedisScriptDefinition& redisScript(RedisScript script);

} // namespace xmq
```

`RedisStorage` public API, added stage by stage below:

```cpp
// Lifecycle and identity
[[nodiscard]] const sptk::URL& url() const;
[[nodiscard]] sptk::SRedisLane sharedLane() const;          // round-robin, never closed by the caller
[[nodiscard]] sptk::SRedisLane dedicatedLane(std::chrono::milliseconds readTimeout = {},
                                             std::chrono::milliseconds connectTimeout = {}) const;
[[nodiscard]] sptk::SRedisLane dedicatedLaneAt(const sptk::URL& url,
                                               std::chrono::milliseconds readTimeout = {},
                                               std::chrono::milliseconds connectTimeout = {}) const;

[[nodiscard]] sptk::DateTime now() const;                    // TIME, replaces Storage::storageClockOffset
[[nodiscard]] std::string storageIdentity(bool clusterIdentity = false) const;
void clearNodeState(const std::string& nodeName, const std::string& sessionNamespace = {}) const;

// Scripts
void                  loadScript(const sptk::SRedisLane& lane, RedisScript script) const;
[[nodiscard]] sptk::Variant evalScript(const sptk::SRedisLane& lane, RedisScript script,
                                       const std::vector<std::string>& keys,
                                       const std::vector<std::string>& args) const;
[[nodiscard]] sptk::Variant evalScriptSha(const sptk::SRedisLane& lane, RedisScript script,
                                           const std::vector<std::string>& keys,
                                           const std::vector<std::string>& args) const;
void waitAof(const sptk::SRedisLane& lane, int local, int replicas,
             std::chrono::milliseconds timeout) const;

// Closes the lane's connection and drops any partially read reply. The next use of the lane
// throws; the owner must acquire a fresh one. This is Coordinator::step()'s discard-on-error.
void discard(const sptk::SRedisLane& lane) const;

// Statistics and admin
struct Statistics { bool connected{}; std::optional<int64_t> keys;
                    std::optional<int64_t> usedMemory, usedMemoryPeak;
                    std::optional<std::string> dataDirectory; };
[[nodiscard]] Statistics statistics() const;                 // dedicated lane, each field its own try
[[nodiscard]] std::string configGet(const sptk::SRedisLane& lane, const std::string& name) const;
void configSet(const sptk::SRedisLane& lane, const std::string& name, const std::string& value) const;
void configRewrite(const sptk::SRedisLane& lane) const;

// Probe by arbitrary endpoint (no PING: the handshake is the check, as today)
static void probeReachable(const std::string& host, uint16_t port,
                           const std::string& user, const std::string& password, int database);
```

### Stage 0 — primitives, storage layer, `Server` (the gate)

Add `RedisLane`, `RedisKeys`, `RedisScripts`, and the lifecycle/identity/script/admin methods above.
Open connections only through `RedisStorage`: the pool keeps its async error handler, `dedicatedLaneAt`
applies the same handler and the caller's timeouts.

Migrate:

- `storage/RedisStorage.cpp` — `connect`, `clear`, `makeConnection` use the new lane and
  `clearNodeState` implementation; `storageIdentity` moves out of `common/StorageIdentity.h` into a
  private helper and the header is deleted or reduced to the script definition.
- `storage/Storage.cpp` — `storageClockOffset`/`getCurrentTime` call `m_server->getRedisStorage()->now()`
  and keep the 30-second resample and cache. `clearNodeState` delegates. `connect`/`initialize`/
  `disconnect` no longer own `m_redis`; `m_redis` is deleted from `Storage.h`.
- `storage/RedisConnection.*` — its own `m_redis` and `getRedis()` go. `readServerTime` and
  `clearNodeState` either become private helpers of `RedisStorage` or disappear.
- `storage/StorageConnection.*` — `connect(const SDatabase&, const SRedisConnect&)` and
  `initialize(const SRedisConnect&, bool)` lose the connection parameter; `create` takes the facade
  or nothing. Check every caller before changing the signature.
- `server/Server.cpp` — the membership check at `:370-383` becomes
  `redisStorage->clusterMembership()` (stage 2 adds the cluster registry; until then the call may go
  through `ClusterRegistry::membership(*redisStorage->sharedLane(), nodeId)`);
  `lookUpSessionThen` (`:2345-2366`) becomes `redisStorage->getSessionRecordAsync(lane, clientId, cb)`
  with the lane obtained once per connection setup, not per call.
- `server/Server.cpp:427-442` `registerNodeTask(const SRedisConnect&)` is a dead stub; delete it and
  its declaration, or change it to take the facade if something references it.

Gate criterion: `git grep -n "getRedis()" server/Server.cpp storage/Storage.h storage/RedisConnection.h`
returns nothing, and the build is green.

**Do not remove `Storage::getRedis()` yet** if stage 1 is not in the same change: mark it
`[[deprecated("use RedisStorage")]]` so the remaining callers are visible in the build log. Stage 1
removes it entirely.

### Stage 1 — sessions, delivery, retained

Add session/delivery/retained methods to `RedisStorage`:

```cpp
using RedisFields = sptk::RedisConnect::KeysAndValues;

void getSessionRecordAsync(const sptk::SRedisLane& lane, std::string_view clientId,
                           std::function<void(const sptk::Variant&)> done) const;
[[nodiscard]] std::optional<std::string> waitSessionRecord(const sptk::SRedisLane& lane,
                                                           std::string_view clientId,
                                                           std::chrono::milliseconds timeout) const;
void storeSessionRecord(const sptk::SRedisLane& lane, std::string_view clientId,
                        const sptk::Buffer& record, bool linkNode) const;
void storeSessionRecordAsync(const sptk::SRedisLane& lane, std::string_view clientId,
                             const sptk::Buffer& record, bool linkNode,
                             std::function<void()> done = {}) const;
void moveSessionToNodeAsync(const sptk::SRedisLane& lane, std::string_view clientId,
                            std::string_view fromNode, std::string_view toNode,
                            const sptk::Buffer& record) const;
void removeSession(const sptk::SRedisLane& lane, std::string_view clientId,
                   std::string_view nodeName, bool removeMessages) const;
void removeSessionByIdAsync(const sptk::SRedisLane& lane, std::string_view clientId,
                            bool removeMessages) const;

struct SessionBatch
{
    std::string           clientId;
    std::optional<std::string> record;
    RedisFields           messages;
    std::vector<std::string> qos2;
};
[[nodiscard]] std::vector<SessionBatch> loadNodeSessions(const sptk::SRedisLane& lane,
                                                         std::string_view nodeId,
                                                         size_t batchSize = 2048) const;

void storeDeliveryAsync(const sptk::SRedisLane& lane, std::string_view key, std::string_view field,
                        const sptk::Buffer& record, std::function<void(bool)> done) const;
void removeDeliveryAsync(const sptk::SRedisLane& lane, std::string_view key, std::string_view field,
                         std::function<void(size_t)> done) const;
void markQos2ReceivedAsync(const sptk::SRedisLane& lane, std::string_view clientId,
                           const std::string& messageId) const;
void clearQos2ReceivedAsync(const sptk::SRedisLane& lane, std::string_view clientId,
                            const std::string& messageId) const;

[[nodiscard]] RedisFields loadRetained(const sptk::SRedisLane& lane, std::string_view nodeId) const;
void storeRetainedAsync(const sptk::SRedisLane& lane, std::string_view nodeId,
                        std::string_view topic, const sptk::Buffer& record) const;
void clearRetainedAsync(const sptk::SRedisLane& lane, std::string_view nodeId,
                        std::string_view topic) const;
```

Migration:

- `storage/PersistentObject.*` — replace `sptk::SRedisConnect m_redis` and `getRedis()` with
  `SRedisLane m_lane` and `const SRedisLane& lane()`. Delete the dead default
  `removeRecordAsync` and `m_key` (`PersistentObject.h:497-503,517-522`): `m_key` is never assigned,
  so the method could only ever send `DEL ""`. Verify with `git grep` that nothing calls it.
- `server/ClientSession/PersistentClientSession.*` — `m_redisConnection` becomes `m_lane`; the
  constructor takes the lane from `RedisStorage::sharedLane()` instead of `getRedis()`. All
  `setValue*`/`getValue*`/`getHash*`/`addSetMembers*`/`deleteSetMembers*`/`deleteKeys*` calls become
  the corresponding facade methods. Keep the callback chains (e.g. `SET` then `SADD` in the same
  callback) on the same lane.
- `server/MessageDelivery.*` — `PersistentObject(clientSession->lane())`; `PendingWrite` stores
  `SRedisLane` instead of `SRedisConnect`; `flushPendingWritesLocked` calls
  `RedisStorage::storeDeliveryAsync` on that lane. The ordering comment stays and now names the lane.
- `server/ClientSession/ClientSession.cpp` — QoS2 methods (`:2126`, `:2146`) call the facade. The
  REL branches are touched in stage 2 only.
- `server/ClientSession/ClientSessionManager.cpp` — `load(storage, nodeId)` uses
  `redisStorage->loadNodeSessions(dedicatedLane(), nodeId)`. One dedicated lane for the whole
  restore, one `waitForAsyncCompletion` per batch, exactly as today. Delete `Storage::getRedis()`.
- `server/Subscription/RetainedMessages.*` — constructor receives `SRedisStorage` (or reaches it via
  `server()->getRedisStorage()`); `load` uses `loadRetained` on a dedicated lane, `store`/`clear` use
  `storeRetainedAsync`/`clearRetainedAsync` on a lane owned by the object for its lifetime.
  `SubscriptionManager.cpp:172-203` keeps its order ("storage before statistics"); the facade must
  offer a way to wait (`waitForWrites`) if the current code relies on it.
- `Storage::getRedis()` and `Storage::m_redis` are deleted.
- `storage/RedisStorage.h` keeps `sessionMessagesHash` only until the last caller is gone; then it
  is deleted and `redis::sessionMessages()` is the only builder.

### Stage 2 — cluster and reliable writer

- `server/Cluster/ClusterRegistry.h/.cpp` — owns an `SRedisLane`, exposes the four registry
  operations (`readSnapshot`, `membership`, `removeOfflineMember`, `clearClusterState`) with their
  current signatures minus the `SRedisConnect` parameter. The `Snapshot` type stays in
  `Coordinator.h` or moves here; either way `storage/` does not see it.
- `server/Cluster/Coordinator.*` — `m_redis`/`m_redisUrl` become `SRedisLane m_lane`; the 16 scripts
  are referenced by `RedisScript` and run through `evalScript`. `step()` keeps `started` before the
  call and the discard-on-error behaviour: the facade's lane must expose a way to discard
  (`RedisStorage::discard(lane)`), or `Coordinator` re-acquires a lane after an exception. Do not
  silently reuse a connection that saw a partial read.
- `server/Cluster/RetainedSync.*` — same; `CommitScript` becomes `RedisScript::RetainedCommit`.
- `server/Cluster/Cluster.cpp`, `ServerNodes.cpp`, `ServerNode.cpp` — replace the nine `getRedis()`
  calls and the local `RedisConnect` with facade/registry calls. `Cluster.cpp:425-474` currently
  reopens a connection from `storage->getRedis()->getRedisUrl()`; it becomes a cluster registry
  operation on the storage's own lane.
- `server/ReliableMessageStore.*` — constructor gets `SRedisLane` from `RedisStorage`; `SCRIPT LOAD`,
  `EVALSHA` and `WAITAOF` go through `loadScript`/`evalScriptSha`/`waitAof`. The `NOSCRIPT` retry and
  the `WAITAOF 1 0 5000` timeout are preserved literally. `Transaction` staging stays as it is; only
  the transport changes.
- `common/StorageIdentity.h` — delete; the script lives in `RedisScripts.cpp`.
- `server/ClientSession/ClientSession.cpp` REL branches and `SubscriptionManager.cpp` REL branches
  now call the facade-backed `ReliableMessageStore` unchanged. If a signature there still mentions
  `SRedisConnect`, change it to the lane.

### Stage 3 — `ControlService` and admin

Add URI-scoped methods; each opens a dedicated lane at that URI and closes it on return:

```cpp
[[nodiscard]] ClusterRegistrySnapshot snapshotAt(const sptk::URL& url,
                                                 std::chrono::milliseconds timeout = 1000ms) const;
[[nodiscard]] int membershipAt(const sptk::URL& url, std::string_view nodeId) const;
bool removeOfflineMemberAt(const sptk::URL& url, std::string_view nodeId,
                           std::chrono::milliseconds timeout = 1000ms) const;
void moveNodeSessionSet(const sptk::URL& url, std::string_view ns,
                        std::string_view from, std::string_view to) const;

struct AofSettings { std::string appendOnly, appendFsync; };
[[nodiscard]] AofSettings readAofSettings(const sptk::URL& url) const;
void validateAofWritable(const sptk::URL& url, const AofSettings& current) const;
[[nodiscard]] AofSettings configureAof(const sptk::URL& url, bool durable) const;
void restoreAof(const sptk::URL& url, const AofSettings& previous) const;
```

- Replace all 14 local `RedisConnect` constructions in `ControlService.cpp`; keep each site's
  timeout (1500 ms probe, 1000 ms cluster paths, none in `SettingsControl` and
  `moveNodeSessionSet` where there is none today) and its error behaviour (`nullopt` vs throw).
- `GetStatistics` (`:3567-3644`) uses `statistics()`. That method must open a **dedicated** lane:
  today it issues synchronous `executeCommand` on a pool connection that also carries async session
  writes, and the neighbouring code already says raw commands must never share that socket. If the
  current code accidentally works because `INFO memory` fails to parse under RESP3, keep the same
  per-field try/catch so the panel behaves identically.
- AOF admin keeps its strict order: `CONFIG SET appendfsync`, then `appendonly`, then `REWRITE`,
  re-read and verify, then `WAITAOF`; rollback via `restoreAof` inside the same method. It must be
  one dedicated lane, never the pool.
- `probeReachable` keeps the handshake-only semantics and the 1500 ms timeout. Do not add `PING`.

### Stage 4 — close the door

- Delete `RedisStorage::getRedis()`, `Storage::getRedis()`, `RedisConnection::getRedis()`,
  `PersistentObject::getRedis()`.
- Delete `Storage::m_redis`, `RedisConnection::m_redis`, `RedisStorage::makeConnection` from the
  public surface if it can become private (it already is). Delete
  `RedisStorage::sessionMessagesHash`; with it goes the `server/ClientSession/ClientSession.h`
  include from `storage/RedisStorage.h`, which is the last `storage/` -> `server/` dependency in
  this layer.
- Update the 20 test files that construct `RedisConnect` only where the production signature changed.
  Tests that need a raw connection for setup may keep one through a test-only helper in
  `test/StorageTests/TestStorage.*`; production headers must not expose it.
- Add a guard so the leak cannot return. Prefer a small CTest-less check run by `make` only if the
  project already has such a hook; otherwise document the grep and add it to the release checklist:
  `git grep -n "sptk::RedisConnect\|SRedisConnect" -- 'server/*.h' 'common/*.h' 'client/*.h'` must
  return only `storage/`-internal hits.
- Update `doc/persistence/StorageBackends.md:100-119` ("Where the current code resists"): the table
  of 35 calls is no longer true; replace it with a sentence that the facade owns connections and a
  pointer to `storage/RedisStorage.h`. The persistence design text is not on the website, so no
  `xmq_web_site` mirror is needed. If any user-facing page still says `getRedis`, fix it in both
  repositories.

## Hard cases

1. **Affinity vs pool.** `sharedLane()` round-robins, but a session must keep one lane. Store the
   lane in the session; do not call `sharedLane()` per write.
2. **`ReliableMessageStore` must not share.** Its lane is dedicated, serialised, and owns the
   `SCRIPT LOAD` state (`EVALSHA` needs the server-side script cache to be warm on the same
   connection). A round-robin lane would turn every second call into `NOSCRIPT`.
3. **`Coordinator` discard-on-error.** If the facade swallows the exception while the connection is
   half-read, the next tick reads the previous reply. Preserve `m_redis.disconnect()` semantics.
4. **Blocking `WAITAOF` for up to 10 minutes.** It belongs to a dedicated lane in `ControlService`,
   never to the shared pool and never under `m_mutex` of the pool.
5. **`Statistics` on the pool is a latent bug.** A synchronous `INFO` on a connection with queued
   async writes can read another command's reply. Fix it by using a dedicated lane as part of this
   work; do not preserve the bug for fidelity.
6. **`clearNodeState` uses `SMEMBERS` + batched `DEL`, never `FLUSHDB`.** Keep `RedisConnection`'s
   logic; only its location changes.
7. **Namespace.** `Storage::sessionNamespace()` (GUID + `:`) is applied by the callers today. The
   key builders take it explicitly; `RedisStorage` must not guess it from the node name.
8. **URL decoding once.** `redisConnectionUrl()` is applied in `RedisStorage`'s constructor
   (`:31`). `dedicatedLaneAt(url)` receives a configured URL, not `getRedisUrl()` of a live
   connection. Type the parameter as `sptk::URL` and document that it is configured, or keep a
   `ConfiguredRedisUrl` wrapper.
9. **Timeouts differ per call.** 1500 ms probe, 1000 ms cluster snapshot, none in `SettingsControl`,
   the coordinator's own tick timeout, 5000 ms `WAITAOF`. Pass them in; do not normalise.
10. **Error swallowing differs per call.** A cluster snapshot failure is `nullopt` ("unknown"), a
    setup probe throws. Keep the split at the call site, not inside the facade.

## Tests

Run the existing suite; add only what the facade needs to be reviewable:

1. `test/RedisFacadeTests.cpp`
   - `sharedLane()` returns a working lane in round-robin; two calls may differ.
   - `dedicatedLane()` opens a second connection; destroying it closes it (`isConnected()` is false
     afterwards on a probe connection, or the server's `CLIENT LIST` count drops).
   - every `RedisScript` has a non-empty body and a key count that matches the `KEYS` references in
     the body.
   - `redis::sessionMessages("ns:", "c1")` equals `ns:session_c1_messages`; the cluster key
     builders return the literal names in this brief.
2. `test/RedisFacadeOrderingTests.cpp`
   - one lane: `storeDeliveryAsync` then `removeDeliveryAsync` on the same key/field; a subsequent
     read finds nothing, and the removal callback ran after the store callback. This is the
     `MessageDelivery` invariant in isolation.
3. `test/RedisLaneLifecycleTests.cpp`
   - a dedicated lane whose command throws is discarded; the next command on a fresh lane works.
   - `waitAof` on a lane where AOF is off returns without hanging (guard with a short timeout).
4. Existing persistence tests (filter `XMQ_Persistent*`, `XMQ_Qos2*`, `XMQ_Storage*`,
   `XMQ_Cluster*`) must pass unchanged. Do not weaken an assertion to make the facade fit.

## Build, test, check

```bash
cd /home/alexeyp/workspace/xmq_public
cmake .
make -j8 xmq_unit_tests xmq_server
./test/xmq_unit_tests --gtest_filter='XMQ_RedisFacade*:XMQ_RedisLane*:XMQ_Persistent*:XMQ_Qos2*:XMQ_Storage*:XMQ_Cluster*'
./test/xmq_unit_tests                      # full suite, in-process broker, needs Redis on 6379
./xmq_server --check-config -c xmq_server.conf
```

If Redis is unreachable, report the run as unverified with the exact error, never as passed. The
full suite is the evidence that the refactor changed nothing; a filtered run alone is not.

The bench comparison is the owner's step, not the implementing model's: after each stage, the owner
runs `LoadTest/stand_run.py --version <V>` on the home stand (or the AWS set) and compares
`Point-To-Point-60K-persistent` p50 against the 1.2.2 baseline. The model must not run the stand.

## Must not happen

- Do not add a `StorageBackend` interface, SQLite or PostgreSQL here. That is the next brief.
- Do not change the number of connections, the round-robin order, the 1000-write window, the async
  error handler, or the `clean_start` semantics.
- Do not add `MULTI`/`EXEC`/`WATCH`, pub/sub, or a new Redis command that is not already in the
  codebase.
- Do not move a synchronous command onto the shared pool to avoid opening a lane; that is the bug
  this brief removes.
- Do not rename user-facing settings (`max_redis_connections`, `persistence.uri`,
  `persistence.redis_uri`). `max_storage_connections` belongs to the backend brief.
- Do not edit `service/CServerLimits.*` or `service/CXmqWSDL.cpp`.
- Do not commit or push. Do not reformat files you touch. Do not change `xmq_server.conf`. Do not run
  the load-test stand or any release step.
- Do not create files in `Testing/`, `reports/` or `tasks/`.

## Acceptance criteria

Each item names the command and the observable result; paste the command and its output. A check
that could not be run is reported as unverified with the reason, never as passed. Criteria 1-4 are
the gate for calling stage 0 done; 5-7 close stages 1-3; 8-10 close stage 4.

1. `cmake . && make -j8 xmq_unit_tests xmq_server` exits 0. Paste the last build line and
   `git diff --stat`.
2. `git grep -n "getRedis()" -- server/Server.cpp storage/Storage.h storage/RedisConnection.h`
   prints nothing after stage 0 (or only the `[[deprecated]]` declaration with its reason). Paste it.
3. `git grep -n "sptk::RedisConnect\|SRedisConnect" -- storage/RedisLane.h storage/RedisStorage.h`
   shows the connection only as a private member of `RedisLane`; `storage/RedisLane.h` has no public
   method that returns it. Paste the header's public section.
4. `git grep -n "EVAL\|EVALSHA" -- server/ common/` finds no script body; every Lua literal is in
   `storage/RedisScripts.cpp`. Paste the grep and the script count.
5. `./test/xmq_unit_tests --gtest_filter='XMQ_RedisFacade*:XMQ_RedisLane*'` reports `[  PASSED  ]`
   with the three new test suites named. Paste the summary block.
6. `./test/xmq_unit_tests` (full suite) reports `[  PASSED  ]` and the same number of tests as
   before the change plus the new ones. Paste the first and last lines of the summary.
7. `./xmq_server --check-config -c xmq_server.conf` exits 0 and prints `is valid`. Paste the output.
8. `git grep -n "getRedis()" -- 'server/*' 'common/*' 'client/*' 'storage/*'` prints nothing.
   Paste it.
9. `git grep -n "sptk::RedisConnect\|SRedisConnect" -- 'server/*.h' 'common/*.h' 'client/*.h'`
   prints only `storage/` paths. Paste it.
10. `git diff doc/persistence/StorageBackends.md` shows the "Where the current code resists" table
    replaced with the new statement; paste the hunk. If `xmq_web_site` was touched, paste
    `cd ~/workspace/xmq_web_site && node scripts/sync-documentation.js --check` and its exit code.

After the whole program: the owner's bench run of `Point-To-Point-60K-persistent` on the home stand
must land within run-to-run spread of the 1.2.2 baseline, with no dropped publishes and the same
p50. Record it in `LoadTest/results/Bench/<version>/`; a run outside that band is a regression of
this refactor and blocks the release.
