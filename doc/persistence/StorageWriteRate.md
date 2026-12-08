# What persistence costs: measured write rates

Two questions, two instruments:

1. **What does the broker ask of storage?** Measured against a running broker on the home stand:
   the standard persistent publish scenario, and a backlog scenario built to force every publish
   into storage.
2. **What can each engine take in that shape?** Measured by `persistence/persistence_bench`, which
   writes the same records - key, position in a session's queue, packed bytes - and commits them a
   batch at a time.

The broker runs were taken on 2026-12-09 against XMQ 1.2.2 built on thinker11; the engine figures
were reworked the same day after the SQL schema was brought to the shape a backend needs (see
[What the first set of SQL numbers got wrong](#what-the-first-set-of-sql-numbers-got-wrong)).

## The broker, standard scenario

`Point-To-Point-60K-persistent`: 60 000 publishers at 1 msg/s, 60 000 subscribers, QoS 1, 16 B
payload, 600 s, both sides with `clean_session = false`. Broker with `persistence.enabled = true`,
`redis://theater:6379/1`, `max_redis_connections = 2`, `max_queued_writes = 1000`,
`ack_after_store = false`, `clean_start = true`.

| Figure | Value |
|---|---|
| Published | 37 801 514 (63 022/s) |
| Message records written (HSET) | **836** |
| Records removed on acknowledgement (HDEL) | 836 |
| Session records (SET) | 180 000 |
| Subscription records (SADD) | 120 000 |
| Redis commands, whole run | 421 705 over 662 s (637/s) |
| Broker `stored_messages` gauge | 0 in every sample |
| Broker `write_capacity_pauses_total` | 0 |
| p50 publish-to-deliver latency | 189 µs |

A record is written only if its delivery has not finished within the 10 ms write-behind window,
and 836 of 37.8 million did not. Storage here is a session directory, not a message store: the
240 000 session and subscription records written during the connect storm are the entire load.

The same is true at twice the rate. `Point-To-Point-50K-50K-50K-100K` (100 000 msg/s) run with
persistence on and off, one after the other on the same broker: p50 **221 µs with persistence,
218 µs without**, and Redis was asked to write **no message records at all** - the scenario's
subscribers are `clean_session = true`, so there are no queues to fill and every delivery fits
inside the 10 ms window. The tail that grows at 100 000 msg/s belongs to the broker, not to
storage: the same scenario in the 1.2.2 bench record (persistence off) shows p99 660 µs,
p99.9 9.9 ms, max 31.6 ms at 517% CPU.

## The broker, backlog

320 persistent sessions subscribed to one topic, disconnected, then `xmq_pub` paced to write into
them: every publish is stored once per session, so a publish rate of 200/s is a storage rate of
64 000 records/s.

| Point | Publishes/s | Records/s asked | Records written | Dropped | Write-capacity pauses | HSET cost |
|---|---|---|---|---|---|---|
| A | 200 | 64 000 | 2 880 000 in 45.0 s | 0 | 14 | 1.50 µs |
| B | 315 | 100 800 | 4 536 000 in 45.0 s | 0 | 2 336 | 1.53 µs |

Neither point dropped a message: the per-session queue limit is 16 384 and the deepest queue
answered with 18 000 records only when a third run reused a full queue, which is also what a
2 173 420-message drop count in that discarded run came from. Redis spent about 15% of one core at
point B. The 1000-write window throttled the publishers (2 336 pauses) before Redis was saturated:
with two connections this is the broker profile's own ceiling, not the engine's.

## The engines, in the schema a backend needs

```
record_id   BIGSERIAL PRIMARY KEY     -- SQLite: INTEGER PRIMARY KEY, the rowid
session_id  BIGINT NOT NULL           -- indexed: restoring a session reads by it
record      BYTEA NOT NULL            -- SQLite: BLOB
```

plus `CREATE INDEX ... ON t (session_id)`. The key exists because a delete has to find its row by
it; the session index exists because restoring a node reads a session's queue, and without it that
read scans the table. Both cost something on every insert, which is why the table the first
measurements used - a composite primary key on `(session_id, seq)` and no surrogate id - flattered
the result.

`persistence_bench`, 320 sessions, 64-byte records, one transaction per batch, `--verify` counting
every run back, `synchronous_commit = on` for PostgreSQL and `PRAGMA synchronous = FULL` with WAL
for SQLite - the settings that correspond to the broker's Durable mode.

**PostgreSQL**

| Table state | Threads | Batch | Acks deleted | Records/s | Batch p50 |
|---|---|---|---|---|---|
| empty | 2 | 1 000 | - | 132 502 | 14.3 ms |
| 5 000 000 rows already there | 2 | 1 000 | - | 73 677 | 15.1 ms |
| 5 000 000 rows | 2 | 1 000 | 900 000 | 70 034 | 17.8 ms |
| 5 000 000 rows | 4 | 1 000 | 900 000 | 75 609 | 20.5 ms |
| churned 5M-row table, kept between runs | 2 | 1 000 | 400 000 | 39 648 | 18.8 ms |
| churned 5M-row table | 2 | 5 000 | 400 000 | 132 273 | 60.0 ms |
| churned 5M-row table | 4 | 5 000 | 400 000 | 180 431 | 82.4 ms |

**SQLite** (one writer, batch 1 000, local NVMe)

| Table state | Threads | Acks deleted | Records/s | Batch p50 |
|---|---|---|---|---|
| empty | 1 | - | 58 131 | 16.3 ms |
| 2 000 000 rows | 1 | - | 70 940 | 9.0 ms |
| 2 000 000 rows | 1 | 450 000 | 31 100 | 8.1 ms |

Filling a table is itself worth knowing: five million rows of prefill run at 53 000-57 000 rows/s
on PostgreSQL and 46 000-65 000 on SQLite, so a backlog built up over a long run is written at the
lower rate, not the headline one.

## What the numbers say

- **The hot path is not where storage is measured.** In the standard scenario the broker could run
  on any of the three engines: 836 records in eleven minutes. Even at 100 000 msg/s with
  persistence on, Redis was asked for nothing. Only the backlog separates the engines.
- **An empty table is not a table.** PostgreSQL writes 132 000 rows/s into an empty table and
  73 000 into one that already holds five million - 1.8 times slower before a single delete. A
  churned table that has been through inserts and deletes is slower again: 39 600 rows/s at batch
  1 000. Any figure quoted without the table state is a figure about an empty table.
- **Batch size, not thread count, decides whether PostgreSQL makes 60 000/s.** At batch 1 000 on a
  churned table it lands at 39 600 - which is the 40 000-45 000 that was measured years ago
  without batching. At batch 5 000 the same table takes 132 000. This is the single most important
  number for the SQL backend's design: the write path has to hand storage large batches.
- **Acknowledgement deletes are affordable.** 900 000 row deletes interleaved with 1 000 000
  inserts cost PostgreSQL about 5% of the insert rate; the delete itself runs at a p50 of 7.8-10 ms
  per 1 000 rows. On SQLite the same interleaving halves throughput, because the single writer
  serialises inserts behind deletes.
- **SQLite is viable for what it is for.** 31 000 records/s with acknowledgements is enough for a
  backlog of 40-50 thousand a second only at batch 1 000 exactly; it is a niche engine for a small
  single node, and its ceiling belongs in `capabilities` and in the manual.
- **PostgreSQL with `synchronous_commit = on` reaches the 60 000 records/s a backlog needs**, with
  roughly 15% margin at batch 1 000 and a factor of two at batch 5 000. That is what makes the
  "already have PostgreSQL, do not want Redis" deployment honest rather than a compromise.

## What the first set of SQL numbers got wrong

The first runs of the tool, recorded here before the schema was fixed, wrote into a table with a
composite primary key `(session_id, seq)`, no surrogate key, and started from an empty table every
time. They read 114 000 records/s for PostgreSQL at batch 1 000 and 76 000 for SQLite. Both were
measurements of a table nobody would run, and the difference is not marginal: with a surrogate key,
a session index, a populated table and acknowledges, the same PostgreSQL configuration gives
39 600-73 700 depending on whether the table has been churned.

Two further traps worth keeping:

- **The filesystem decides SQLite's number.** The first runs wrote the database under `/tmp`, which
  is tmpfs here: a run there reported 790 000 records/s with `synchronous = FULL`, an fsync to
  memory. Every SQLite figure above is on the NVMe filesystem under `/home`.
- **A `BulkQuery` that names the key and is not asked for the ids lost every batch but the first
  in SPTK 5.6.24.** It appends `RETURNING <key>` either way and only read that result set when ids
  were wanted; the pending rows then swallowed the following inserts on that connection without an
  error (400 rows reported written, 100 in the table), and on SQLite the commit failed with "cannot
  commit transaction - SQL statements in progress". Fixed in SPTK `91f8aeac`, which reads the rows
  to the end always; that fix is not in a release yet. The tool still assigns `record_id` itself,
  which is both a workaround for a SPTK that does not have it and a measurement choice: the index a
  serial key maintains is the same index, and only the sequence call per row is missing.

## Method notes

- **A batch is one commit, and that is enforced in the tool**: an explicit transaction around the
  statements `BulkQuery` emits. Without it SQLite would commit every 400-row statement separately
  and the measured unit would silently change.
- **Redis writes are one hash per session, pipelined, with the in-flight window that the broker's
  `max_queued_writes` names.** The tool's `--window` is that setting.
- **The broker profile is not the published bench set.** It is a diagnostic profile
  (`~/bench-persist-1.2.2` on thinker11, its node row in `xmq_node` recreated by
  `../persistence/stand/bench-persist-row.sql`), because the bench profile keeps its settings in
  the database and its rewritten configuration file drops the `persistence` section. Results from
  it belong in this document, not under `LoadTest/results/Bench/`.
- **Acknowledges are deleted in ascending key order**, which is the in-order drain of a backlog.
  An acknowledgement pattern that deletes at random would cost more.

## Reproducing

```bash
# The broker side, per point: restart with persistence on, create the offline sessions, publish.
xmq_sub -h thinker11 -u user -P '...' -c -x 3600 -q 1 -t bulk/test -n 320 -i bulk-sub-
xmq_pub -h thinker11 -u user -P '...' -t bulk/test -n 200 -q 1 -g 315 -r 14175 --max-inflight 1024

# The engine side: a populated table, then acknowledgements while inserting.
persistence/build/persistence_bench --backend postgresql \
    --uri postgresql://user:secret@host/persistence_bench \
    --records 1000000 --batch 5000 --threads 2 --sessions 320 --sync on \
    --prefill 5000000 --backlog 100000 --verify
```
