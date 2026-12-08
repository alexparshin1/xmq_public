# persistence_bench

A storage-engine measurement tool, built and kept apart from the broker on purpose: it answers
"how many records a second can this engine take, in the shape the broker writes them", and nothing
here is compiled into `xmq_server`. It exists because the plan for a pluggable storage backend
(see [../doc/persistence/StorageBackends.md](../doc/persistence/StorageBackends.md)) needs the
engines compared in one instrument, before and after the backend exists.

## Build

The tool uses the same SPTK release the broker does, and reads `../cmake/FindSPTK.cmake`:

```bash
cd persistence
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j8
```

Nothing outside this directory is built or changed; the broker's CMake does not see it.

## Run

```bash
./build/persistence_bench --backend postgresql \
    --uri postgresql://user:secret@host/persistence_bench \
    --records 1000000 --batch 1000 --threads 2 --sessions 320 --sync on --verify
```

```
=== persistence_bench ===
  backend   postgresql://*****@host/persistence_bench
  writer    postgresql, table bench_message, one transaction per batch, 5000 rows per statement
  threads   2, batch 1000, sessions 320, payload 64 B
  records   1 000 000
  elapsed   8.740 s
  rate      114 458 records/s
  batch     p50 14.17 ms, p95 21.68 ms, p99 129.23 ms, max 165.05 ms
  verify    1 000 000 records counted back
```

`--help` lists every option. The ones that decide a result:

| Option | Meaning |
|---|---|
| `--backend` | `redis`, `postgresql`, `sqlite3` |
| `--uri` | `redis://host:port/db`, `postgresql://user:pass@host/db`, `sqlite3://localhost//absolute/path.db` |
| `--records`, `--batch` | How much is written, and how many records make one commit |
| `--threads` | Writer threads, each with its own connection. SQLite has one writer; more threads queue against its write lock |
| `--window` | Redis only: records allowed in flight before a writer waits. This is the broker's `persistence.max_queued_writes` |
| `--sessions` | Distinct sessions the records are spread over - the broker's hashes (Redis) or the `session_id` cardinality (SQL) |
| `--sync` | Durability per commit: `default`, `off`, `normal`, `on`, `remote` |
| `--prefill` | SQL only: write this many rows before timing anything, so the run measures a table that already has rows and a live index |
| `--backlog` | SQL only: after each batch, delete the oldest rows until a thread holds no more than this. That is the acknowledgement path, and it is metered separately |
| `--verify` | Count the records back after the run and fail if they do not match |
| `--keep` | Leave the records in place instead of deleting them |

## What a run does

Records are laid out the way the broker stores a queued message: a key (the session and a hash, or
a row with a `record_id` of its own plus its `session_id`), and a packed record whose header
carries the session and position, padded to `--payload` bytes. The SQL table is the one a backend
would run, indexes included:

```sql
record_id  BIGSERIAL PRIMARY KEY   -- SQLite: INTEGER PRIMARY KEY, the rowid
session_id BIGINT NOT NULL         -- indexed: restoring a session reads by it
record     BYTEA NOT NULL
```

A batch is one commit:

- **Redis** - one pipelined group of `HSET`s per session, issued without waiting for the previous
  batch, with `--window` bounding the records in flight. The layout is `bench_<session>_messages`,
  field = position, value = record.
- **SQL** - one explicit transaction around the statements `BulkQuery` emits. `BulkQuery` builds a
  multi-row insert out of `UNION ALL` terms; SQLite refuses more than 500 of them, so a batch is
  split across statements of 400 rows (5 000 on PostgreSQL) inside the one transaction. The record
  id is assigned by the tool and inserted explicitly. Asking `BulkQuery` for the inserted ids makes
  it append `RETURNING`, and in SPTK 5.6.24 a batch that named the key without asking for the ids
  lost every batch but the first on that connection (fixed in SPTK `91f8aeac`, not yet released).
  Assigning the id here is both a workaround and a measurement choice: the index a serial key
  maintains is the same index, and only the sequence call per row is missing.

Runs start from an empty store and delete what they wrote unless `--keep` is given. The tables and
keys are named by the tool, so a run never touches a broker's own state in the same database: the
Redis keys are `bench_*`, the table is `--table` (`bench_message` by default).

## Reading a number

- **Batch size dominates.** Two threads at batch 1 000 and four at batch 5 000 are different
  instruments; record both.
- **`--sync` decides what the number means.** `on`/`full` includes the commit's fsync or the
  replica wait; `off` measures the write pipeline.
- **Name the filesystem for SQLite.** A database under `/tmp` on this machine is tmpfs, where an
  fsync is a memory write: a run there reported 790 000 records/s with `synchronous = FULL`, ten
  times what the NVMe gives.
- **The tool's Redis figure is not a prediction of the broker.** It writes records and nothing
  else; the broker at 100 780 records/s was also delivering 120 000 MQTT messages a second. The
  comparable numbers are engine-to-engine within this tool, and broker-to-broker between runs of
  the bench set.

An empty table is not a table: PostgreSQL writes 132 000 rows/s into an empty one and 73 000 into
one that already holds five million, before a single delete. `--prefill` exists so that the number
describes the table a broker would actually be writing into, and `--backlog` so that it includes
the deletes an acknowledgement performs.

Measured results, with the broker's own write rates beside them, are in
[../doc/persistence/StorageWriteRate.md](../doc/persistence/StorageWriteRate.md).
