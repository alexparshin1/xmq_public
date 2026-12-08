# Storage backends: the layer, the contract, the stages

Planned for 1.2.4. This is the contract to settle before any of it is written; the measurements it
rests on are in [StorageWriteRate.md](StorageWriteRate.md).

## What the broker asks of storage

Three units of work, and they are not the same unit:

- **single record** - a session, a subscription, a retained message. A connect storm writes about
  240 000 of them in half a minute and then almost nothing.
- **batch of message records** - the hot path. Measured at 100 780 records/s when messages cannot
  be delivered, i.e. in the same order as the publish rate itself. The batch, not the record, is
  what a backend can make durable: one pipelined group on Redis, one transaction on SQL.
- **iteration over a prefix** - restoring a node's state at start.

Everything the layer exposes follows from those three.

## The interface

```cpp
namespace xmq {

using RecordKey  = std::string;    // key within the node's own namespace
using RecordData = sptk::Buffer;   // PersistentObjectPacker output; the layer does not parse it

struct BatchItem { RecordKey key; RecordData record; };

class XMQ_EXPORT StorageBackend
{
public:
    virtual ~StorageBackend() = default;

    virtual void connect() = 0;
    virtual void disconnect() = 0;
    virtual void initialize(bool cleanStart) = 0;
    [[nodiscard]] virtual bool persistent() const = 0;

    // Single records: sessions, subscriptions, retained values.
    virtual void put(const RecordKey& key, const RecordData& record, Completion done) = 0;
    virtual void erase(const RecordKey& key, Completion done) = 0;

    // Hot path. One call is one unit of atomicity and of durability: either every record in the
    // batch is applied or none is, and the completion means "applied" - on a durable
    // configuration, after the commit that the configured guarantee names.
    virtual void writeBatch(std::span<const BatchItem> batch, Completion done) = 0;
    virtual void eraseBatch(std::span<const RecordKey> keys, Completion done) = 0;

    // Restoring a node: every record under this prefix, in whatever order the engine returns it.
    virtual void forEach(std::string_view keyPrefix,
                         const std::function<void(const RecordKey&, const RecordData&)>& visit) = 0;

    // Drops this node's state, never the whole database: another node may share it.
    virtual void clearNode() = 0;

    // The clock every node compares against. Behind a cluster this must be one clock; for a
    // single-host backend it is the host's.
    [[nodiscard]] virtual sptk::DateTime now() const = 0;

    struct Capabilities
    {
        bool   durable;          // ack_after_store is possible at all
        bool   cluster;          // may serve as the cluster's shared storage
        size_t maxBatchRecords;  // the largest batch one commit can carry
        bool   backendClock;     // the clock is shared by every node
    };
    [[nodiscard]] virtual Capabilities capabilities() const = 0;
};

using SStorageBackend = std::shared_ptr<StorageBackend>;

} // namespace xmq
```

Two rules that keep the layer from leaking:

1. **Atomicity exists only at batch granularity.** Today Redis gets it from one `EVAL` and SQL
   from one transaction. An interface with arbitrary transactions or scripts would carry Lua into
   the Redis implementation and nothing comparable into the SQL one, and every caller would start
   to depend on the differences.
2. **The key layout belongs to the implementation.** Today `RedisStorage::sessionMessagesHash()`,
   `Storage::sessionNamespace()` and `PersistentObject` expose `<guid>:<session>_messages` to the
   session layer. A SQL backend cannot be asked to imitate that layout; the layer takes the layout
   and each backend keeps its own.

`Capabilities` replaces the checks that are hard-coded today (`Server.cpp`: `ack_after_store
requires persistence.enabled=true, clean_start=false and max_queued_writes=0`, and its refusal to
fall back to memory). A backend that cannot honour the requested configuration is refused at
start with the reason its capabilities name, not with a Redis-shaped message.

## What stays outside

Cluster coordination is not message storage. `Coordinator.cpp` keeps `ZADD cluster:members`,
hands clients to live nodes with `RPUSH`, and holds leases; `RetainedSync.cpp` runs its own Lua.
None of that is a record write. It becomes a second, small interface - `ClusterRegistry` - with a
Redis implementation first. Until a SQL implementation exists, a SQL backend declares
`capabilities.cluster = false` and the broker refuses cluster mode on it, exactly as it refuses
`ack_after_store` on a configuration that cannot deliver it.

## Where the current code resists

`getRedis()` is the leak to remove first: **35 calls across 13 files**.

| File | Calls |
|---|---|
| `server/Cluster/Cluster.cpp` | 9 |
| `server/MessageDelivery.cpp` | 6 |
| `server/ClientSession/PersistentClientSession.cpp` | 5 |
| `server/Server.cpp` | 4 |
| `server/Subscription/RetainedMessages.cpp` | 2 |
| `server/Cluster/ServerNodes.cpp` | 2 |
| `storage/Storage.h`, `storage/RedisStorage.{h,cpp}`, `storage/RedisConnection.h`, `storage/PersistentObject.h` | 1 each |
| `server/ControlService.cpp`, `server/ClientSession/ClientSessionManager.cpp` | 1 each |

The first five files are the real work: the session, delivery, retained and cluster paths each
reach into Redis for something the layer does not yet express. `MessageDelivery`'s write-behind
queue (`storeRecordBehind`, `awaitWriteCapacity`, `flushPendingWrites`) becomes the batch feed;
`ReliableMessageStore`, today a standalone Redis transaction writer, becomes the durable
implementation detail behind `writeBatch` rather than a Redis object the broker holds.

## The three backends

| | Redis | PostgreSQL | SQLite |
|---|---|---|---|
| `writeBatch` | one pipelined group of `HSET`s per session, one `EVAL` for the durable path | one transaction over multi-row `INSERT` | same, one writer |
| `eraseBatch` | `HDEL` group | `DELETE ... WHERE` | same |
| `put` (retained) | `HSET` / `SET` | `INSERT ... ON CONFLICT` | `INSERT ... ON CONFLICT` |
| `forEach` | `SCAN` by prefix | `SELECT ... WHERE key LIKE`, paged | same |
| batch limit | memory | 65 535 parameters / columns | 500 compound terms, 32 766 variables |
| durable | `WAITAOF` after `appendfsync always` | `synchronous_commit = remote_apply` | `PRAGMA synchronous = FULL` |
| cluster | yes | yes, once `ClusterRegistry` exists | no |

The batch limit is not a formality: SPTK's `BulkQuery` builds a multi-row insert out of `UNION
ALL` terms, and SQLite refuses more than 500 of them ("too many terms in compound SELECT"). A
batch therefore has to be split across statements inside one transaction, or SQLite needs a
`VALUES`-based multi-row insert of its own. PostgreSQL takes 5 000 rows in a statement without
difficulty. This is what `maxBatchRecords` exists to express.

Two constraints the measurements already forced, and they belong to the SQL backend rather than to
the layer:

- **The schema needs a surrogate key and a session index**, not a composite key over the session's
  own fields: an acknowledgement names the row it removes, and restoring a node reads a session's
  queue. A table without them is 1.8 times faster to write and not a table the broker could run.
- **`BulkQuery::insertRows` cannot be asked for the inserted ids on SPTK 5.6.24.** It appends
  `RETURNING <key>`, and with a reused query object only the first batch is inserted while the
  rest are silently lost; on SQLite the commit then fails with "SQL statements in progress".
  Building a fresh `BulkQuery` per batch fixes the loss and costs an order of magnitude. A SQL
  backend either assigns the key itself, as the measurement tool does, or needs this fixed in
  SPTK first - it must not inherit it.

## Configuration

`persistence.uri` names the backend by scheme; `persistence.redis_uri` stays as an alias so an
existing configuration keeps working, and a URI with both is refused. `max_redis_connections`
becomes `max_storage_connections`, still the number of connections the write path spreads over.
`clean_start` means the same thing everywhere and clears this node's state only.

## Stages

1. **The interface, with Redis behind it, and no behaviour change.** Same `EVAL`, same two
   connections, same 1000-write window; `getRedis()` call sites rewritten one at a time with the
   bench set re-run between them. This is reviewable by diff and carries the whole risk.
2. **SQLite behind the same interface.** It closes the gap the comparison reports name - embedded,
   single-file persistence for a single node - and it is the backend with the least surface: no
   network, no dialects to speak, no cluster.
3. **PostgreSQL (and MySQL through the same code) for what SQLite cannot promise:** a replica, PITR,
   a commit that survives the host. Different URIs, one implementation.
4. **`ClusterRegistry` in SQL** - a decision of its own, not a consequence of the first three.

## Acceptance

The same two runs, per backend, on the home stand:

- `Point-To-Point-60K-persistent` - the hot path must not get more expensive. Redis on 1.2.2 did
  p50 189 µs with storage almost idle; anything further from that is a regression of the broker,
  not of the backend.
- The backlog run (320 offline persistent sessions, publishers paced to fill them) - the ceiling
  must be at least the publish rate the scenario offers, which is 60 000 records/s in the shape
  measured, with zero dropped publishes.

The numbers to beat are in [StorageWriteRate.md](StorageWriteRate.md). A backend that cannot reach
the ceiling is not disqualified, but its limit goes into `capabilities` and into the manual: a
documented ceiling is honest, a run that silently drops the backlog is not.
