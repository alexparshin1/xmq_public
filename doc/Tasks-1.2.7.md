# XMQ 1.2.7 — tasks

## Planned

- [ ] **0. Install a 1.2.5 cluster and switch it to 1.2.6.**

  Prove the rolling-upgrade path from item 11 of `doc/HiveMQGapPlan.md` with two real released
  builds: a three-node XMQ 1.2.5 cluster is installed from the 1.2.5 package/image, then each
  node is moved to 1.2.6 one at a time without scaling the cluster to zero, followed by a
  rollback to 1.2.5 inside the one-minor compatibility window.

  **Prerequisites and artefacts**

  - A working three-node 1.2.5 cluster: Kubernetes via the operator (three pods on `1.2.5`), or
    the home test cluster with the `1.2.5` server binary. Redis and the shared accounts database
    are shared as usual.
  - Before 1.2.7 starts, the 1.2.6 release packages and the broker image
    `alexeyparshin/xmq:1.2.6` must already be published in Docker Hub (the default image the
    operator uses for `spec.version: "1.2.6"`). Verify with `docker manifest inspect
    alexeyparshin/xmq:1.2.6` or `docker pull alexeyparshin/xmq:1.2.6` before touching the
    cluster; the Kubernetes node images must be reachable from every worker, or pre-pulled from
    that published tag. For the home test cluster place the published 1.2.6 package binary at
    `~/cluster.run/xmq_server-next` on every node's host.
  - A client load/check that crosses nodes while the upgrade runs: an MQTT subscriber and
    publisher on different nodes, a retained message check, and a persistent session that
    reconnects across nodes (for the test cluster, `LoadTest/Cluster/rolling-upgrade.json`).

  **Procedure**

  1. Install the three-node cluster on XMQ 1.2.5 and verify it is healthy: all three nodes are
     members, a coordinator is leading, messages and retained messages cross all nodes, and a
     persistent session can move between nodes. Record the node versions, IDs and initial state.
  2. Start the crossing-node load/checks. Upgrade **one node only** to 1.2.6:
     - Operator: set `spec.version: "1.2.6"` (and `spec.image` when a custom image is used). The
       StatefulSet may replace pods one ordinal at a time; do not scale it to 0.
     - Test cluster/manual: replace that node's binary/package and restart only that node
       (`test_cluster.sh upgrade <node> ~/cluster.run/xmq_server-next`).
  3. Wait until the upgraded node is Ready again and rejoined the cluster: `UpgradeComplete` is
     not required yet, but `ReadyReplicas` includes the node, it is in `cluster:members`, its
     links to the other two nodes are open, and it has learned the subscriptions/retained state.
     Confirm the crossing-node publish/retained checks and session migration still pass.
  4. Repeat for the second and third node, one at a time, always waiting for the previous node
     to be Ready and linked. When all three run 1.2.6, `UpgradeComplete=True`, `Ready=True`, all
     brokers report 1.2.6, and the cluster is still serving clients.
  5. Roll back inside the declared window: change `spec.version` back to `1.2.5` (operator) or
     return nodes one at a time to the 1.2.5 binary (`test_cluster.sh upgrade node …`). Confirm
     the same routing/retained/session checks pass while old and new nodes coexist and after all
     nodes are back on 1.2.5.

  **Acceptance criteria**

  1. Initial cluster reports three nodes on 1.2.5, with a coordinator and working cross-node
     MQTT/retained delivery; evidence is the recorded cluster status and check output.
  2. During the upgrade no step scales the StatefulSet to 0: `spec.replicas` stays 3 and
     `status.updatedReplicas` advances one pod at a time; evidence is `kubectl get sts`/`rollout
     status` output (or `test_cluster.sh status` and node versions at each step).
  3. At each intermediate step the cluster contains both 1.2.5 and 1.2.6 nodes, is linked, and
     passes the cross-node publish, retained-message and session-migration checks without loss
     beyond normal takeover; evidence is the check output and session owner/queue observations.
  4. At the end of the upgrade all three nodes report 1.2.6, `UpgradeComplete=True`,
     `Ready=True`, and the same checks still pass; evidence is `kubectl get xmqcluster` conditions
     and check output (or `xmq_scn_cluster` PASS summary).
  5. After rollback within the compatibility window all three nodes report 1.2.5 again and the
     checks pass; evidence is the version/status output and check output.
  6. The task records the published 1.2.5 and 1.2.6 package versions and confirms the operator
     pulled the published `alexeyparshin/xmq:1.2.6` image from Docker Hub (image ID/digest,
     `docker manifest inspect` or `kubectl get pod -o jsonpath='{.status.containerStatuses[0].imageID}'`).
     The 1.2.6 image is a release prerequisite, not something built or patched during 1.2.7.

  **What must not happen**

  - Do not use `scale` to 0 or stop all brokers for the 1.2.5 → 1.2.6 step; the point is a
    rolling upgrade inside the compatibility window.
  - Do not reuse the 1.2.5 image under a 1.2.6 tag, change `VERSION.txt` in the release tree,
    build a substitute image, or change `spec.image` away from the published
    `alexeyparshin/xmq:1.2.6` during the test; 1.2.6 must be the Docker Hub release image.
  - Do not upgrade two nodes at the same time on the home test cluster, and do not run two load
    tests at once.
  - Do not delete node PVCs, `xmq_node.id`, or the shared Redis/accounts data between steps;
    rollback must work without restoring storage.
