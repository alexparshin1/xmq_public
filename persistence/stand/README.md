# Broker-side harness for the write-rate measurements

Two numbers need a running broker rather than a storage engine: how much the broker asks of
storage in the standard scenario, and how much it can push when every publish must be stored. The
engine side is `persistence_bench` one directory up. This directory holds what a repeat run needs,
so that 1.2.4 compares against a recorded method and not against memory.

Home stand only: thinker10 is the client, thinker11 the broker, `theater` the Redis and PostgreSQL
host. None of it belongs in `LoadTest/results/Bench/` - the bench profile keeps persistence off,
and these runs measure with it on.

## The persistence profile

The bench profile cannot be used for this: a node whose settings live in the shared database gets
its configuration file rewritten into a bootstrap stub on every start, and the stub drops the
`persistence` section. A profile that carries its own settings works, and needs three things on
thinker11:

1. `~/bench-persist-1.2.2/` - a copy of a bench profile (`xmq_server.conf`, `xmq_node.id`,
   `xmq_extensions.d` symlink, `restart.sh`).
2. A row in `xmq_node` keyed by that profile's `xmq_node.id`, with `persist_enabled = 1`,
   `persist_max_redis_connections = 2`, `persist_max_queued_writes = 1000`,
   `persist_clean_start = 1` and `redis_uri = redis://theater:6379/1`. Without the row the broker
   starts with persistence off and says so in its log; `bench-persist-row.sql` creates it.
3. `prometheus.enabled = true` in the profile's `xmq_server.conf`, port 9184, so the run can be
   sampled: `xmq_broker_publish_received_total`, `stored_messages`,
   `write_capacity_pauses_total`, and the per-session queue behaviour.

Check the start says what it should before measuring:

```
Persistence database: redis://theater:6379/1
<server_events> Using storage at theater:6379
```

## The two runs

**Standard.** `LoadTest/Point-To-Point-60K-persistent.json` through
`LoadTest/run_scenario_set.py` with `--restart-cmd` pointing at the profile's `restart.sh`,
`--stats-host thinker11`, `--nic` the client NIC, and inside `redis-cli -h theater -n 1 info
commandstats` snapshots before and after. HSET is the message record count; SET and SADD are the
sessions and subscriptions of the connect storm.

**Backlog.** Offline subscribers first, then publishers:

```bash
# 320 persistent sessions, subscribed, then gone: their queues must be stored.
xmq_sub -h thinker11 -u user -P '...' -c -x 3600 -q 1 -t bulk/test -n 320 -i bulk-sub-
# Kill it to disconnect; the sessions and their subscriptions stay.
ps -o pid= -C xmq_sub | xargs -r kill

# 315 publishes/s, each stored once per offline session: 100 800 records/s.
xmq_pub -h thinker11 -u user -P '...' -t bulk/test -n 200 -q 1 -g 315 -r 14175 --max-inflight 1024
```

`Publish-Bulk-backlog.json` is the same shape as a scenario file, kept for the record; `xmq_scn`
refuses it because the scenario loader insists on equal publisher and subscriber counts, which is
why the publishers are driven by `xmq_pub` instead.

Keep the deepest queue under `queue_limits.max_size` (16 384 by default) or the broker drops
publishes for a full queue and the run measures the queue limit instead of the storage:
315 publishes/s for 45 s is 14 175 per session, 200/s for 45 s is 9 000. A run that starts with a
queue already full reports millions of drops - that is the queue, not the engine.

## Reading the result

`redis-cli info commandstats` deltas are the truth: HSET is one stored message record, HDEL one
removed on acknowledgement. The Prometheus counters explain the rest - `publish_received_total` is
what the client published, `stored_messages` stays at zero while deliveries keep up,
`write_capacity_pauses_total` counts the times the 1000-write window made publishers wait, and any
`publish_dropped_total` above zero means a session queue filled.

Allowing a moment after the publishers stop before the second snapshot: writes are asynchronous,
and a snapshot taken immediately misses whatever is still in flight (a 4.5-million-record run read
as 3.3 million that way, while the records were in Redis a second later).
