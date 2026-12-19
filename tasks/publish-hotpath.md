# MQTT PUBLISH hot path

## 1. Partition large fan-outs before queueing

`MessageDeliveryThreads::fanOutMessage()` matches and deduplicates recipients through
`SubscriptionManager::matchMessage()`. The original implementation counts recipients per
shard, then every active worker walks the full result and filters it again. Partition the
finished matches once. Queue only nonempty remote shards; keep the existing origin shard,
`SubscriptionManager::shardOf()` mapping, per-shard recipient order, and inline and durable
paths. Transfer ownership of the entries, including their subscription metadata.

The existing 32-recipient threshold can already let publishes overtake one another when
subscription churn moves consecutive messages across it. Keep that separate from this
experiment; compare ordering with a fixed subscriber set.

## 2. Reuse mount-stripped messages

`SubscriptionManager` currently looks up the stripped topic and rebuilds the payload buffer
for each mounted recipient. Reuse the transformed message for recipients with the same
resulting topic within a publish. Keep recipient-specific QoS, flags and subscription IDs
in the dispatch, and preserve cluster metadata handling.

## 3. Avoid the moved-session lock on idle clusters

`Cluster::movedSessionsMatching()` acquires `m_movedMutex` on every ordinary cluster
publication, even without migrations. Measure an empty-table fast path and check its
visibility against concurrent move registration, expiry and reconnect.

## 4. Profile point-to-point delivery

Measure allocation and CPU cost for `MessageDelivery::create()` and contention in
`SystemStatistics::registerSentData()`. Use profile results to decide whether to change
delivery allocation or aggregate counters. Preserve QoS acknowledgements, queue limits,
and totals reported through `$SYS` and the control API.

## 5. Stop mutating the subscription tree during retained matching

`Subscriptions::matchSessionsForDelivery()` passes `message.isRetain()` to
`findExactMatch()`, which can insert under a reader lock. Check whether the insertion is
needed now that retained storage is updated before matching. Avoid taking a writer lock
for every retained `$SYS` publication.

## Acceptance criteria

1. **Fan-out:** run `XMQ_FANOUT_SHARDS=4 ~/.local/bin/xmq-tests-locked build/test/xmq_unit_tests --gtest_filter='ShardMappingTests.*:XMQ_ScenarioTests.BasicFanOutScenario:XMQ_ScenarioTests.BasicPointToPointScenario'` and report the test summary. Show the diff demonstrating one shard lookup per matched recipient and no scans of other shards. Compare base and patch on `LoadTest/Fan-Out-5-1000-5-250K-5min.json` with the same client, broker configuration and load; report broker CPU, throughput, p50/p99 and missing/duplicate deliveries. Include a point-to-point control and verify increasing publish sequence at each recipient in a fixed-membership fan-out.
2. **Mounts:** show an allocation profile for a large-payload fan-out to multiple recipients on one mount, before and after. Capture received topic, payload, QoS, retain flag and subscription IDs for mounted and unmounted clients to establish wire equivalence.
3. **Cluster:** report before/after throughput, p99 and mutex contention with no migrated sessions, plus a migration run with traffic in flight. Include counts for deliveries before CONNACK, missing deliveries and duplicates.
4. **Point-to-point:** attach broker CPU and allocation profiles under the same load, with samples attributed to delivery allocation and statistics. For any follow-up change, report p50/p99, CPU, throughput, drops and counter totals.
5. **Retained matching:** show the diff removing the reader-lock mutation or proving a write lock is held at every insertion. Report retained replay, clear and `$SYS` subscription test results, and a concurrent retained-publish/subscribe run.

For each check that cannot be run, report the blocker rather than marking it as passed.
