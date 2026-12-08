# What persistence costs: measured write rates

Two questions, two instruments:

1. **What does the broker ask of storage?** Measured against a running broker on the home stand:
   the standard persistent publish scenario, and a backlog scenario built to force every publish
   into storage.
2. **What can each engine take in that shape?** Measured by `persistence/persistence_bench`, which
   writes the same records - key, position in a session's queue, packed bytes - and commits them a
   batch at a time.

Both were taken on 2026-12-09. The broker was XMQ 1.2.2 built on thinker11.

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

## The engines, same records

`persistence_bench`, 1 000 000 records, 320 sessions, 64-byte records, one transaction per batch,
`--verify` counting every run back.

| Backend | Threads | Batch | Durability | Records/s | Batch p50 |
|---|---|---|---|---|---|
| Redis | 2 | 1 000 | as configured | 512 546 | 3.1 ms |
| Redis | 2 | 5 000 | as configured | 776 765 | 8.2 ms |
| SQLite | 1 | 1 000 | `synchronous = NORMAL`, WAL | 72 889 | 4.7 ms |
| SQLite | 1 | 1 000 | `synchronous = FULL`, WAL | 76 903 | 9.6 ms |
| SQLite | 2 | 1 000 | `synchronous = FULL`, WAL | 57 132 | 28.7 ms |
| PostgreSQL | 2 | 1 000 | `synchronous_commit = on` | 114 458 | 14.2 ms |
| PostgreSQL | 2 | 1 000 | `synchronous_commit = off` | 134 328 | 10.1 ms |
| PostgreSQL | 4 | 5 000 | `synchronous_commit = on` | 161 507 | 88.5 ms |
| PostgreSQL | 6 | 1 000 | `synchronous_commit = on` | 138 954 | 30.8 ms |

Holding at scale: PostgreSQL, 4 threads, batch 5 000, `synchronous_commit = on`, 5 000 000 records
- 148 766 records/s. SQLite, 1 thread, batch 1 000, `synchronous = FULL`, 3 000 000 records -
76 404 records/s.

## What the numbers say

- **The hot path is not where storage is measured.** In the standard scenario the broker could run
  on any of the three engines: 836 records in eleven minutes. Only the backlog separates them.
- **The backlog needs 60 000 records/s, not 100 000 and not 500 000.** All three engines reach it
  on this hardware, and PostgreSQL reaches it with durability left on, at 114 000 records/s from
  two connections.
- **Batch size dominates, thread count does not.** PostgreSQL at 2 threads and batch 1 000 beats
  6 threads at the same batch; the gain from 2 to 4 threads comes with batch 5 000. SQLite loses
  a third of its throughput at 2 threads, because it has one writer and the second thread only
  queues against the write lock.
- **SQLite is viable, with a ceiling.** ~76 000 records/s on the local NVMe with `synchronous =
  FULL` is enough for a 60 000 records/s backlog and not enough for much more. That is a published
  number, not a defect: `capabilities.maxBatchRecords` and the manual should say so.
- **Redis in this instrument is far faster than the broker's use of it** (500-780 thousand/s
  against the broker's 100 780/s). The difference is the delivery work and the broker's two
  connections with a 1000-write window, not the engine. Comparing the two numbers directly would
  be wrong, and the tool's README says so.

## Method notes and traps

- **The filesystem decides SQLite's number.** The first runs wrote the database under `/tmp`, which
  is tmpfs here, and reported 790 000 records/s with `synchronous = FULL` - an fsync to memory.
  The figures above are on the NVMe filesystem under `/home`. Any SQLite measurement must name the
  filesystem it ran on.
- **A batch is one commit, and that is enforced in the tool**: an explicit transaction around the
  statements `BulkQuery` emits. Without it SQLite would commit every 400-row statement separately
  and the measured unit would silently change.
- **Redis writes are one hash per session, pipelined, with the in-flight window that the broker's
  `max_queued_writes` names.** The tool's `--window` is that setting.
- **The broker profile is not the published bench set.** It is a diagnostic profile
  (`~/bench-persist-1.2.2` on thinker11, its node row in `xmq_node` recreated by
  `recreate-bench-persist-row.sql`), because the bench profile keeps its settings in the database
  and its rewritten configuration file drops the `persistence` section. Results from it belong in
  this document, not under `LoadTest/results/Bench/`.

## Reproducing

```bash
# The broker side, per point: restart with persistence on, create the offline sessions, publish.
xmq_sub -h thinker11 -u user -P '...' -c -x 3600 -q 1 -t bulk/test -n 320 -i bulk-sub-
xmq_pub -h thinker11 -u user -P '...' -t bulk/test -n 200 -q 1 -g 315 -r 14175 --max-inflight 1024

# The engine side.
persistence/build/persistence_bench --backend postgresql \
    --uri postgresql://user:secret@host/persistence_bench \
    --records 1000000 --batch 1000 --threads 2 --sessions 320 --sync on --verify
```
