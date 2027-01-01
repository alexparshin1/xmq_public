# XMQ Kubernetes operator (MVP)

The step-by-step guide for creating an `XMQCluster` in kind, with verification after every step,
is `doc/Kubernetes/OperatorPilot-1.2.4.md`; for a lab on three Ubuntu VMs with k3s see
`doc/Kubernetes/OperatorPilot-VMs.md`. The Helm chart under `chart/` installs the operator as one
release instead of applying the manifests by hand.

This directory contains the first half of the operator discussed in
`doc/Kubernetes/KubernetesPilot-1.2.4.md`. It automates the steps that the runbook performs by hand:
CRD, workloads, certificates and initial setup. Redis and PostgreSQL are **external by
default**; setting `spec.redis` or `spec.postgres` lets the operator deploy single-instance
StatefulSets with PersistentVolumeClaims for them.

## What it does

Given an `XMQCluster`, the controller creates or updates:

- a ConfigMap with one broker configuration per pod, generated from the 1.2 schema;
- a ConfigMap with the `user-database` authenticator fragment;
- a headless Service and a NodePort Service;
- a StatefulSet with `OrderedReady` pod management (so only one node creates the SQL schema),
  a PVC per pod for `/etc/xmq`, certificate/CA mounts from Secrets, and a hash of the certificate
  Secrets on the pod template so a renewal rolls the pods;
- a one-shot Job that sets the administrator and cluster account passwords through the broker CLI;
- when `spec.redis` or `spec.postgres` is set, a single-instance Redis and/or PostgreSQL
  StatefulSet with a PersistentVolumeClaim and a Service.

After the Job succeeds, the operator writes the plain cluster secret into
`xmq_cluster_credential` in PostgreSQL, which is required by outgoing cluster links.

The chart under `chart/` installs the operator itself — CRD, RBAC and the manager
Deployment — as one `helm install`. `helm.sh/resource-policy: keep` on the CRD keeps
`XMQCluster` resources alive across `helm uninstall`.

`status.conditions` reports `StatefulSetReady`, `UpgradeComplete`, `SetupComplete`,
`ClusterCredentialReady` and `Ready`. `Ready` becomes true only when all brokers are ready on the
desired version, the upgrade is complete, and cluster links can authenticate.

## Supported versions and platforms

- Supported XMQ versions: **1.2.x from 1.2.1 onward** (`1.2.1` through `1.2.4` are the
  releases it is written for). The operator generates the configuration from the 1.2 schema,
  which stays backward-compatible across 1.2 patch releases; a new minor line needs an operator
  update. `spec.version` is validated and an unsupported value sets `Ready=False` with an
  explanation.
- Target cluster: Kubernetes 1.37 and close minor versions (controller-runtime v0.25 / k8s.io v0.37).
- Image platform: Linux/amd64, matching the published XMQ image. arm64 needs a separate image.
- Go is needed **only to build the operator image**. Kubernetes nodes and the load-test farm do not
  need Go. The operator container is built `CGO_ENABLED=0` on a distroless base.

## Prerequisites

Helm 3 (3.19 verified) for the chart; `make` for the build. The controller tests need the envtest
control-plane binaries (`etcd`, `kube-apiserver`).

Before applying an `XMQCluster`, create:

- a Secret with a common CA (`ca.crt`) and one Secret per pod (`node.crt`, `node.key`) — see
  `doc/Kubernetes/gen-certs.sh`, or set `spec.certManager`;
- a Secret with keys `admin` and `cluster` for the passwords, plus `database` when
  `spec.postgres` is set;
- externally reachable Redis and PostgreSQL, and the `postgres` Go driver can connect via
  `spec.databaseURI` and `spec.redisURI` — unless `spec.redis`/`spec.postgres` ask the
  operator to create them.

## Build and install

```bash
cd operator
make build          # go build ./...
make image          # docker build -t xmq-operator:1.2.1 .
make deploy         # CRD + RBAC + manager
kubectl -n xmq apply -f config/samples/xmq_v1_xmqcluster.yaml
kubectl -n xmq get xmqcluster xmq -o yaml
```

The chart under `chart/` installs the same CRD, RBAC and manager as one release:

```bash
cd operator
make image
helm lint chart
helm install xmq-operator chart/ --namespace xmq-operator-system --create-namespace
helm status xmq-operator -n xmq-operator-system
```

`helm.sh/resource-policy: keep` on the CRD means `helm uninstall` leaves every
`XMQCluster` alone; delete the CRD by hand only when the operator is truly gone.

## cert-manager

With `spec.certManager` set, cert-manager issues the certificates instead of pre-created Secrets:

```yaml
spec:
  caSecret: xmq-ca-bundle
  tlsSecretPrefix: xmq-node-tls
  certManager:
    issuerKind: ClusterIssuer
    issuerName: xmq-selfsigned   # a selfSigned issuer bootstraps the CA
```

The operator creates the CA Certificate `<name>-ca` into `caSecret`, a namespace `Issuer`
`<name>-ca` backed by that Secret, and one Certificate per broker pod `<name>-tls-<i>` into
`<tlsSecretPrefix>-<i>`. The pods mount only `tls.crt` of the CA Secret, never its private key.
The configured issuer only signs the CA Certificate: a `selfSigned` issuer bootstraps the chain,
while a `ca` issuer needs its own CA Secret to exist beforehand.

cert-manager renews the Certificates before `renewBefore`. The operator watches the CA and
per-pod certificate Secrets and puts a hash of them in the StatefulSet pod template annotation
`xmq.sptk.net/certificate-hash`; a renewal changes the hash and Kubernetes rolls the pods in
order, their init containers copying the new key pairs.

## Managed Redis and PostgreSQL

By default `redisURI` and `databaseURI` point at external services. Setting `spec.redis` and/or
`spec.postgres` makes the operator create a single-instance StatefulSet with a
PersistentVolumeClaim and a Service in the cluster namespace:

```yaml
spec:
  credentialsSecret: xmq-credentials   # must also contain the "database" key
  redis:
    storageSize: 2Gi
  postgres:
    storageSize: 5Gi
    user: xmq
    database: xmq
```

The operator points the brokers at `redis://<name>-redis.<namespace>.svc.cluster.local:6379/0`
and at `<name>-postgres` on port 5432. The PostgreSQL password is read from the `database` key
of `credentialsSecret`. `redisURI` and `databaseURI` must stay empty when the corresponding
managed field is set. The managed workloads are single instances with persistent storage, not
an HA setup: for HA point the URIs at an external Redis/PostgreSQL service or operator.
Removing `spec.redis`/`spec.postgres` deletes the StatefulSet and Service but keeps the
PersistentVolumeClaim with the data.

## Version upgrades

Changing `spec.version` inside the one-minor compatibility window (same major, at most one minor
apart; all `1.2.x` releases match) updates the StatefulSet template in place. The StatefulSet
uses `OrderedReady` with `RollingUpdate`: it replaces one pod at a time (highest ordinal first)
and waits for each replacement to be Ready before the next, while the old and new brokers keep
serving the cluster together. `UpgradeComplete` stays False until every pod reports the new
version; `Ready` stays False until all brokers are Ready on that version. Changing
`spec.version` back inside the window is a rollback on the same rolling path, without scaling
to 0.

A jump outside the compatibility window (or a StatefulSet whose applied version is unknown,
such as a custom image with no version annotation) cannot form a mixed-version cluster. The
operator keeps the safe full-stop path for it: scale the StatefulSet to 0, wait until the old
pods are gone, then apply the new image and restore the replica count. A direct jump between
1.2.x versions works because the new brokers migrate the schema on start. Changing `spec.image`
without changing `spec.version` is an ordinary rolling StatefulSet update. The compatibility
contract and test matrix are in `doc/RollingUpgrades.md`.

## Tests

The controller tests run against a real API server through envtest. Install the assets once and
point `KUBEBUILDER_ASSETS` at them, then run the suite:

```bash
go install sigs.k8s.io/controller-runtime/tools/setup-envtest@latest
export KUBEBUILDER_ASSETS="$(setup-envtest use -p path)"
make test
```

## Scope / not included

This MVP manages optional single-instance Redis and PostgreSQL StatefulSets with persistent
storage, but not their HA: for HA use external services through `redisURI` and `databaseURI`.
It integrates with cert-manager: when `spec.certManager` is set, the operator creates a CA
Certificate in `caSecret`, a namespace Issuer backed by that CA and one Certificate per broker
pod, and the init container waits for cert-manager to write the key pairs. cert-manager renews
the Certificates automatically and the operator rolls the StatefulSet whenever a certificate
Secret changes; without cert-manager a manually replaced Secret triggers the same rollout, but
issuing the new certificates stays manual. Version changes inside the 1.2 line roll pods in order without
stopping the cluster, within the one-minor compatibility window; a new minor line still needs an
operator update. The Helm chart is installed with the operator; it
does not deploy Redis or PostgreSQL itself, the reconciler does when requested. The manual
runbook remains the specification and the fallback.

## Layout

| Path | Purpose |
|---|---|
| `api/v1/` | `XMQCluster` CRD types and generated deep-copy methods |
| `controllers/` | reconcile loop: ConfigMaps, Services, StatefulSet, setup Job, SQL credential sync |
| `config/crd/`, `config/rbac/`, `config/manager/`, `config/samples/` | deployment manifests |
| `chart/` | Helm chart: CRD, RBAC and manager Deployment as one release |
| `main.go`, `Dockerfile`, `Makefile` | manager entrypoint and build |
