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
| `--verify` | Count the records back after the run and fail if they do not match |
| `--keep` | Leave the records in place instead of deleting them |

## What a run does

Records are laid out the way the broker stores a queued message: a key (the session and a hash, or
a `session_id` and a `seq`), and a packed record whose header carries the session and position,
padded to `--payload` bytes. A batch is one commit:

- **Redis** - one pipelined group of `HSET`s per session, issued without waiting for the previous
  batch, with `--window` bounding the records in flight. The layout is `bench_<session>_messages`,
  field = position, value = record.
- **SQL** - one explicit transaction around the statements `BulkQuery` emits. `BulkQuery` builds a
  multi-row insert out of `UNION ALL` terms; SQLite refuses more than 500 of them, so a batch is
  split across statements of 400 rows (5 000 on PostgreSQL) inside the one transaction.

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

Measured results, with the broker's own write rates beside them, are in
[../doc/persistence/StorageWriteRate.md](../doc/persistence/StorageWriteRate.md).
