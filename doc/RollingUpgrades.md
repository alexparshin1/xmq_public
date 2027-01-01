# Rolling upgrades and mixed-version clusters

This document is the compatibility contract for a cluster whose nodes run two adjacent XMQ
versions during a rolling upgrade, and the test matrix that proves it. It is the design note
required by item 11 of `doc/HiveMQGapPlan.md`.

## Compatibility window

Let `parseVersion("1.2.5") == (1, 2, 5)` (major, minor, patch). Two XMQ versions are compatible
when:

- they have the same major version; and
- their minor versions differ by at most one (`abs(minorA - minorB) <= 1`).

Patch versions do not narrow the window. All `1.2.x` releases are therefore mutually compatible,
and a `1.2.x` node may share a cluster with a `1.3.y` node while a cluster is moved to the next
minor line. A node on `1.4.x` or `2.0.x` is outside the window and is refused by the cluster
handshake with a diagnostic naming both versions.

The declared rollback window is the same range: while a cluster is upgrading from `V` to `V+1`
within the window, a node or the whole cluster may be returned to `V` without restoring shared
storage first. The operator only takes the non-disruptive rolling path when both the applied and
the requested `spec.version` are inside this window; a jump outside it keeps the safe
stop-all-brokers path.

## Contract by protocol surface

The contract is what an N node must accept from an N+1 peer and what an N+1 node must continue
to accept from an N peer. It is intentionally narrow for one minor step: fields that exist in
the older version keep their meaning, and anything new is optional.

| Surface | Encoding | Compatibility rule |
| --- | --- | --- |
| Cluster link attach (`$CLUSTER/...`, `AttachNode` / `AttachNodeResponse`, `CCluster`) | JSON document parsed as xdoc `CCluster` | The sender reports `m_this_node.xmq_version`; the receiver checks the window before creating a link. Unknown JSON elements are ignored by the generated loader. New fields must have a default so an older sender can omit them. |
| Remote node actions (`cluster/hello`, `cluster/hello-reply/*`, `cluster/join`, `cluster/node-action`) | JSON documents | `xmq_version` is checked against the window, not by equality. Unknown fields are ignored; a response must keep `node_id`, `xmq_version`, `accepted`/`joined`, and `error`. |
| Routed publications and subscription batches (`Batch` envelope) | Binary `ClusterEnvelope` v1, magic `XE`, fixed 12-byte header | The v1 entry layouts (Publish, Subscribe, Unsubscribe, SubscriptionSnapshot) are frozen for the window. New operations must not be added to a v1 stream; a future change needs a negotiated envelope version or a JSON control message. A v1 reader rejects an unknown operation rather than guessing its length. |
| Retained updates (`$CLUSTER/...` retained update) | JSON/structured payload carrying a committed revision and record | Existing fields keep their order and meaning; a receiver ignores fields it does not know. Revisions remain monotonic across the upgrade. |
| Session ownership and migration | Shared Redis keys (`session_*_owner`, node session sets, `cluster:*`) and MQTT session takeover | Key names and value shapes are unchanged across the window. A session record written by N must be readable by N+1 and vice versa; new record fields are appended with an existing "has more data" guard or omitted when default. Queued delivery records retain their existing leading fields. |
| Retained/session storage records | Packed binary records in Redis / SQL | Existing fields stay in place; readers tolerate a record that ends before optional trailing fields, and writers omit optional fields when they take the default. No storage record version bump is required for an N/N+1 step; a format break requires a new record kind or a migration. |
| Coordinator, leases and membership | Redis keys `cluster:members`, `cluster:alive:<guid>`, `cluster:term`, `cluster:coordinator`, `cluster:node:<guid>`, `cluster:names` | Key names and member score/order conventions are unchanged. A coordinator chosen before the upgrade continues to lead; a new-version member has the same lease and admission rules. |
| `$CLUSTER/...` control commands | Topic names + JSON/binary payloads as above | Commands added in N+1 are unknown to N and must be ignorable when sent to a mixed cluster; commands in N stay accepted by N+1. |

## Behaviour during an upgrade

1. A node of version N+1 joins through the normal admission path. The join and attach checks
   accept versions inside the window, so the new node becomes a member, receives the current
   subscription snapshot, retained deletions/revisions and admitted-node list.
2. Existing N nodes keep serving clients and route publications to and from the N+1 node using
   the frozen v1 envelope. Shared-subscription ownership and ordinary subscription forwarding
   are unchanged.
3. A client reconnecting to a different node takes its session over as usual; the session may
   move from an N node to an N+1 node or the reverse. Queued messages and subscriptions follow
   the session record in shared storage.
4. Before a node is replaced, the operator waits for the previous replacement pod to be Ready
   (the StatefulSet `OrderedReady` rolling update does this one ordinal at a time). The broker
   side additionally keeps the old links until the new process has rejoined and synchronized
   subscriptions.
5. Once every node runs N+1, the cluster has completed the upgrade with no planned downtime.
   Changing `spec.version` back inside the window performs the same rolling replacement in the
   reverse direction (rollback).

## Test matrix

| Case | Coverage |
| --- | --- |
| Version parsing and window edges: same version, patch-only steps, adjacent minor, outside window, malformed version | Unit test of `server/Cluster/VersionCompatibility` |
| Mixed-version link acceptance and refusal | Unit cluster tests with nodes started with different reported versions |
| Mixed-version subscription routing and session migration | Cluster unit test: subscriber on one version, publisher on the other, persistent session moves between versions and receives queued/later messages |
| Unknown cluster JSON fields / frozen envelope v1 | Envelope tests and JSON round-trip tests |
| Operator compatible upgrade keeps replicas and rolls one way | Operator unit test: `spec.version` change from `1.2.1` to `1.2.4` keeps replicas at the desired count, updates the template, leaves `UpgradeComplete=False` until `UpdatedReplicas` reaches the count |
| Operator rollback inside window | Operator unit test: changing the version back to `1.2.1` follows the same rolling path without scaling to 0 |
| Operator incompatible jump still stops all brokers first | Operator unit/helper test of the compatibility decision plus the retained safe full-stop branch |
| Three-node cluster upgrade and rollback under load | `LoadTest/Cluster/rolling-upgrade.json` by `xmq_scn_cluster` |

## Out of scope

- Automatic rolling upgrade of the shared SQL schema beyond the existing forward migrations;
  a new minor line that changes the schema must still ship its migration and be validated by
  the normal release tests.
- Mixed-version clusters spanning more than one minor step or a major version.
- Changing the operator-supported XMQ major/minor line: `supportedVersion` continues to limit
  managed configurations to lines the operator knows how to configure.
