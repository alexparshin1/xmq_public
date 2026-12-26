# XMQ 1.2.4 — tasks

Persistent storage is this release's subject. 1.2.3 is connection-setup optimisation and ships
before this one; 1.2.4 takes the storage layer that the broker already has — Redis, reached through
six different connection circuits — and makes it one abstraction: a Redis facade first, then the
interface the plans call `StorageBackend`, then the SQL backends behind it.

The list is ordered. **Item 0 is a gate**: without it every later item would be a rewrite of call
sites rather than a review of storage semantics, and every review would be an argument about
connections.

The contract for items 1-5 is `doc/persistence/StorageBackends.md`; the measurements they rest on
are `doc/persistence/StorageWriteRate.md`; the broker-side harness is `persistence/stand/README.md`.
Those documents are still the place to settle a design question — this file records what is owed,
not how it is written.

## The figure we are chasing

Unlike the connection-setup release before it, this one is not a latency race. The numbers are the
two runs that say storage did not get more expensive:

| Run | What it proves | Target |
|---|---|---|
| `Point-To-Point-60K-persistent` | the hot path with storage almost idle | p50 no worse than the 1.2.2 baseline of **189 µs**; no dropped publishes |
| Backlog (320 offline persistent sessions, publishers paced to fill them) | the ceiling when every publish must be stored | at least the 60 000 records/s the scenario offers, with zero drops |

The 1.2.2 broker measured 37 801 514 publishes with 836 message records written in the standard
run, and 100 800 records/s asked in the backlog run with zero drops. A backend that cannot reach
the ceiling is not disqualified — its limit goes into `capabilities` and into the manual — but a
run that silently drops the backlog is. Both runs are made on the home stand with the profile in
`persistence/stand/`, not with the bench profile, and are not filed under `LoadTest/results/Bench/`
with persistence off.

## Planned

- [ ] **0. Redis operations facade — the gate.**
  Brief: [`tasks/redis-facade.md`](../tasks/redis-facade.md).

  Today `RedisStorage` is a pool with `getRedis()` and no operation of its own; callers hold raw
  `sptk::RedisConnect` from six sources (the pool, `Storage::m_redis`, `RedisConnection`, and one
  owned connection each in `Coordinator`, `RetainedSync` and `ReliableMessageStore`, plus 25 local
  constructions). `getRedis()` has 35 call sites in 13 files; 19 Lua texts live where they are used;
  per-connection ordering is load-bearing in delivery, sessions and the reliable writer.

  The brief turns this into one facade: `RedisStorage` gains every operation, connections become
  opaque `RedisLane` handles, keys move to `storage/RedisKeys.h`, Lua to `storage/RedisScripts.h`,
  and `Storage` stops owning a connection. It is staged so each stage is reviewable by diff:
  primitives and `storage/` first, then sessions/delivery/retained, then the cluster and the
  reliable writer, then `ControlService`, then the removal of `getRedis()` and a grep guard.

  Acceptance is the ten criteria in the brief, in particular: the full unit suite passes with the
  same tests plus the new facade tests, `xmq_server --check-config` is valid, and
  `git grep -n "getRedis()"` over `server/ storage/ common/ client/` prints nothing. The owner's
  bench run of `Point-To-Point-60K-persistent` must stay inside run-to-run spread of 189 µs.

- [ ] **1. `StorageBackend`: the interface, with Redis behind it.**
  `doc/persistence/StorageBackends.md` "The interface" and stage 1.

  A single interface for the three units of work the broker actually has — a single record, a batch
  of message records, and iteration over a prefix — with `put`/`erase`, `writeBatch`/`eraseBatch`,
  `forEach`, `clearNode`, `now` and `capabilities`. Atomicity exists only at batch granularity, and
  the key layout belongs to the implementation, not to the session layer. Redis implements it on
  top of item 0; the same `EVAL`, the same two connections and the same 1000-write window, with no
  behaviour change. `ReliableMessageStore` becomes the durable implementation detail behind
  `writeBatch` rather than a Redis object the broker holds.

  Acceptance: the full suite and `--check-config` are green with no change to what the broker
  writes or how many commands it sends in either measured run; `Capabilities` replaces the
  hard-coded `ack_after_store` checks in `Server.cpp`; a backend that cannot honour the requested
  configuration is refused at start with the reason its capabilities name.

- [ ] **2. `ClusterRegistry` as its own interface.**
  `doc/persistence/StorageBackends.md` "What stays outside".

  Cluster coordination is not message storage. The four registry operations that item 0 introduces
  on the Redis side (`readSnapshot`, `membership`, `removeOfflineMember`, `clearClusterState`) and
  the retained-sync commit become a small interface with a Redis implementation. A SQL backend
  declares `capabilities.cluster = false` and the broker refuses cluster mode on it, exactly as it
  refuses `ack_after_store` on a configuration that cannot deliver it.

  Acceptance: cluster tests pass unchanged; a backend with `cluster = false` is refused with a
  message naming cluster mode, and the refusal is covered by a test; no cluster command remains in
  the generic storage path.

- [ ] **3. SQLite behind the same interface.**
  `doc/persistence/StorageBackends.md` stage 2.

  The embedded, single-file backend for a single node: no network, no dialects, no cluster. It
  closes the gap the broker comparison names. `writeBatch` is one transaction split across
  statements to stay under SQLite's 500-term limit; `forEach` is a paged `SELECT`; `durable` is
  `PRAGMA synchronous = FULL` with WAL.

  Acceptance: the two measured runs on the home stand, filed per backend; `maxBatchRecords` reflects
  the real limit and a larger batch is split rather than refused; a node with SQLite reports
  `cluster = false`; the schema has the surrogate key and session index the measurements forced.

- [ ] **4. PostgreSQL (and MySQL through the same code).**
  `doc/persistence/StorageBackends.md` stage 3.

  What SQLite cannot promise: a replica, PITR, a commit that survives the host. Different URIs, one
  implementation, `synchronous_commit = remote_apply` for durable mode. The `BulkQuery` defect that
  lost every batch but the first is fixed in SPTK `91f8aeac`; until the pinned SPTK carries it, the
  backend assigns the key itself, as the measurement tool does.

  Acceptance: the same two runs per backend; the batch limit from `Capabilities`; a run with
  `ack_after_store` on a durable configuration survives a broker restart with no lost stored
  message.

- [ ] **5. Configuration: one storage URI and one connection count.**
  `doc/persistence/StorageBackends.md` "Configuration".

  `persistence.uri` names the backend by scheme; `persistence.redis_uri` stays as an alias so an
  existing configuration keeps working, and a URI with both is refused. `max_redis_connections`
  becomes `max_storage_connections`, still the number of connections the write path spreads over.
  `clean_start` means the same thing everywhere and clears this node's state only.

  Acceptance: an existing 1.2.2 configuration starts unchanged; a configuration naming both URIs is
  refused with a message naming both; `--check-config` reports the new key and its alias; both
  repository copies of the manual are updated in the same change.

- [ ] **6. Document the layer and its ceilings.**
  The manual page for persistence states what each backend guarantees, what `capabilities` means to
  an operator, and which configurations are refused. A backend with a measured ceiling publishes
  it instead of silently dropping backlog. `doc/persistence/StorageBackends.md` loses its
  "Where the current code resists" section when item 0 has made it false.

  Acceptance: the website and `gui-react/src/documentation/` agree (`node scripts/sync-documentation.js
  --check` exits 0); every `Capabilities` field an operator can hit is described in the manual.

### Follow-ups from the item 0 review

- [ ] **RetainedMessages write lane.** `RetainedMessages::store()` keeps a lane obtained from
  `RedisStorage::sharedLane()` for the object's lifetime, so retained writes share the session
  pipeline and `waitForWrites()` waits for them; this preserves the connection count but couples the
  two. Decide before `StorageBackend` item 1 freezes lane ownership whether retained writes need a
  dedicated lane or an explicit shared-lane contract, and re-measure both persistence runs if a
  connection is added.

- [ ] **Per-GUID namespace end-to-end coverage.** The facade now takes
  `Storage::sessionNamespace()` for session, node-set and retained keys and `clearNodeState()` uses
  it verbatim (no second colon). Add a cluster test that serves a standalone node on a cluster's
  Redis, verifies its keys under `<guid>:`, and checks that clean start/stop removes its state
  without touching the cluster's keys.

- [ ] **Startup without reachable Redis coverage.** `Server` falls back to memory storage when
  `RedisStorage::connect()` fails (unless `ack_after_store` is set), but no unit test exercises the
  fallback. Add one that starts with an unreachable Redis URI, asserts the broker starts in memory
  mode with the warning, and asserts `ack_after_store` still refuses to start.

- [ ] **Sharded-lane test race: `CoordinatorShardingTests.OwnershipCallsUseShardedLanesAndStayOrderedPerClient`.**
  The test dies with an `std::vector<pollfd>` assertion (`__n < this->size()`) in `ShardedRedisPeer::serve()`
  (`test/ClusterTests/CoordinatorRedisRecoveryTests.cpp`, around line 363). It reproduces on a clean
  `1.2.4` checkout with no other changes, and it is a race in the test peer, not in the broker:
  `serve()` rebuilds `descriptors` from `clients` and then loops over `clients` indexing
  `descriptors[i + 1]`, while `::accept()` inside the same poll iteration pushes a new client onto
  `clients`. When the peer accepted a connection during this iteration, `clients.size()` no longer
  matches `descriptors.size()` and the second loop reads past the end of `descriptors`. Fix: keep
  the accepted descriptors and the client list in step in the same pass — rebuild `descriptors`
  after the accept, or index `descriptors` through the same list the loop walks. Until then the
  test must be excluded from a full-suite run, or the full suite will abort at this test.

## Out of scope for 1.2.4

- A SQL implementation of `ClusterRegistry`. The interface is planned; the implementation is a
  decision of its own, not a consequence of items 3-4.
- Changing what the broker stores or when: no new record types, no change to the 10 ms write-behind
  window, the 1000-write window or the queue limits.
- The `persistence/` benchmark tool itself beyond `redisConnectionUrl` hygiene; it is a separate
  project and stays so.
- `utilities/ClusterTestRunner`, which deliberately issues arbitrary Redis commands. It keeps a
  documented escape hatch.
- Replacing Redis as the cluster's shared arbiter in 1.2.4.

## Evidence

Every item lands with the command, the run it produced and the two numbers before and after.
The storage work is measured with the persistence profile in `persistence/stand/`, not with the
bench profile, and the figures are recorded per backend. A diagnostic A/B of one change is run
against a broker built in place and is not filed as a published set. Item 0 is additionally
measured with the published bench set `LoadTest/stand_run.py --version 1.2.4`, because its promise
is "no behaviour change" and that is the instrument that would notice one.
