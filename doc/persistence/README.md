# Persistence backends

Notes for the work planned for 1.2.4: the broker's storage is Redis only, and the next stage is
one abstraction layer with Redis, SQLite and PostgreSQL behind it.

Nothing here describes shipped code. It is the contract to review before implementation starts,
and the measurements the design rests on.

| File | What it holds |
|---|---|
| [StorageBackends.md](StorageBackends.md) | The interface, what each backend must guarantee, how the cluster stays out of it, and the stages of the work. |
| [StorageWriteRate.md](StorageWriteRate.md) | What the broker asks of storage today, measured on the home stand, and what each engine can take in the same shape. |
| [../../persistence/README.md](../../persistence/README.md) | The measurement tool itself: build, usage, what each number means. |

## Why now

A standard persistent publish run writes a record for almost nothing: in
`Point-To-Point-60K-persistent` the broker stored 836 records out of 37.8 million published, and
Redis did 637 commands a second while carrying 120 000 MQTT messages a second. The storage load
appears when messages cannot be delivered - offline persistent sessions, slow subscribers,
fan-out - and there it is the full publish rate. That is the rate a backend has to survive, and
it is what [StorageWriteRate.md](StorageWriteRate.md) measures for each engine.
