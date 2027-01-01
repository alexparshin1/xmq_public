# XMQ 1.2.4 operator — creating an XMQCluster in kind

This guide builds the operator image once, installs it into a local kind cluster, and creates an `XMQCluster`. Redis and PostgreSQL are external at first, so this guide deploys them as simple single-instance workloads inside the same kind cluster; alternatively `spec.redis` and `spec.postgres` let the operator create single-instance StatefulSets with persistent storage
(see `operator/README.md`). No Go is needed on the Kubernetes nodes or on the broker hosts — Go is used only to build the operator image.

The operator and the broker image are both version-pinned. This guide supports **XMQ 1.2.4**.

## Values

Use your own passwords in place of the examples. XMQ's password policy requires at least 8 characters with lowercase and uppercase letters, a digit and a punctuation character; the setup Job fails with `Can't set the password` if the admin or cluster password does not meet it.

```bash
cat > ~/xmq-operator.env <<'EOF'
export XMQ_SOURCE_DIR="$HOME/workspace/xmq_public"
export XMQ_VERSION=1.2.4
export XMQ_SPTK_VERSION=5.6.26
export XMQ_NAMESPACE=xmq
export XMQ_OPERATOR_NS=xmq-operator-system
export XMQ_DB_USER=xmq
export XMQ_DB_PASSWORD='Change-This-Database-Password1'
export XMQ_DB_NAME=xmq
export XMQ_ADMIN_PASSWORD='Change-This-Admin-Password1'
export XMQ_CLUSTER_PASSWORD='Change-This-Cluster-Password1'
EOF
chmod 600 ~/xmq-operator.env
set -a; . ~/xmq-operator.env; set +a
```

**Check.**

```bash
echo "$XMQ_VERSION $XMQ_NAMESPACE $XMQ_OPERATOR_NS"
```

**Expected result:** 
```
1.2.4 xmq xmq-operator-system`.
```

## 1. Tools on the build machine

Ubuntu VM with 4 vCPU, 8 GB RAM, 60 GB free disk. Install Docker, kubectl, kind, Helm, openssl, jq
and Go 1.27 (Go is needed only here, for the operator image):

```bash
sudo apt update
sudo apt install -y docker.io openssl jq curl
sudo usermod -aG docker "$USER"          # log out and back in
mkdir -p ~/.local/bin
curl -fsSL -o ~/.local/bin/kubectl \
  "https://dl.k8s.io/release/$(curl -fsSL https://dl.k8s.io/release/stable.txt)/bin/linux/amd64/kubectl"
curl -fsSL -o ~/.local/bin/kind https://kind.sigs.k8s.io/dl/v0.33.0/kind-linux-amd64
curl -fsSL -o /tmp/helm.tgz https://get.helm.sh/helm-v3.19.0-linux-amd64.tar.gz
tar -C ~/.local -xzf /tmp/helm.tgz && mv ~/.local/linux-amd64/helm ~/.local/bin/helm
curl -fsSL -o /tmp/go.tgz "https://go.dev/dl/$(curl -fsSL 'https://go.dev/VERSION?m=text' | head -1).linux-amd64.tar.gz"
mkdir -p ~/.local/go-root && tar -C ~/.local/go-root -xzf /tmp/go.tgz
export PATH="$HOME/.local/bin:$HOME/.local/go-root/go/bin:$PATH"
```

**Check.**

```bash
docker info | grep 'Server Version'
kubectl version --client
kind version
helm version
go version
```

**Expected result:** a Docker `Server Version` line, a kubectl client version, `kind version v0.33.0`, Helm `v3.19.0...`, and `go version go1.27...`.

## 2. Build both images

```bash
cd "${XMQ_SOURCE_DIR}"
docker build --no-cache --pull \
  --build-arg XMQ_VERSION="$XMQ_VERSION" \
  --build-arg SPTK_VERSION="$XMQ_SPTK_VERSION" \
  -t "alexeyparshin/xmq:$XMQ_VERSION" "${XMQ_SOURCE_DIR}/docker"

cd "${XMQ_SOURCE_DIR}/operator"
make build                              # go build ./...
make image IMG="xmq-operator:$XMQ_VERSION"
```

**Check.**

```bash
docker run --rm --entrypoint xmq_server "alexeyparshin/xmq:$XMQ_VERSION" --version
docker image inspect "xmq-operator:$XMQ_VERSION" >/dev/null && echo operator-image-ok
helm lint chart
helm template xmq-operator chart --namespace "$XMQ_OPERATOR_NS" | grep -c '^kind:'   # 5
```

**Expected result:** `XMQ server 1.2.4`, `operator-image-ok`, `helm lint` reports `0 chart(s) failed`, and the template count is `5`.

## 3. Create the kind cluster

`${XMQ_SOURCE_DIR}/doc/Kubernetes/kind-config.yaml` describes one control-plane and three workers, and maps host ports
`11883 → MQTT`, `18884 → MQTT+SSL`, `19184 → metrics`, `18885 → web interface`. Those mappings
target the fixed NodePorts of the manual pilot guide; the operator allocates NodePorts dynamically,
so step 9 reaches the metrics through `kubectl port-forward` instead.

```bash
kind create cluster --config "${XMQ_SOURCE_DIR}/doc/Kubernetes/kind-config.yaml" --wait 180s
```

**Check.** All four nodes are `Ready`:

```bash
kubectl get nodes -o wide
```

**Expected result:** `xmq-model-control-plane`, `xmq-model-worker`, `xmq-model-worker2` and `xmq-model-worker3` are all in `Ready` state.

## 4. Load images into the nodes

```bash
docker pull -q redis:8-alpine
docker pull -q postgres:16-alpine
docker pull -q alpine:3.20
for image in "alexeyparshin/xmq:$XMQ_VERSION" "xmq-operator:$XMQ_VERSION" \
             redis:8-alpine postgres:16-alpine alpine:3.20; do
  kind load docker-image "$image" --name xmq-model
done
```

**Check.**

```bash
for n in xmq-model-worker xmq-model-worker2 xmq-model-worker3; do
  docker exec "$n" ctr -n k8s.io images ls | grep -E 'alexeyparshin/xmq|xmq-operator'
done
```

**Expected result:** every worker prints both `alexeyparshin/xmq:1.2.4` and `xmq-operator:1.2.4`.

## 5. Deploy the external dependencies

They are ordinary Kubernetes workloads, but **not managed by the operator**.

```bash
kubectl create namespace "$XMQ_NAMESPACE"
kubectl -n "$XMQ_NAMESPACE" create deployment redis --image=redis:8-alpine -- \
  redis-server --appendonly yes
kubectl -n "$XMQ_NAMESPACE" expose deployment redis --port=6379

kubectl -n "$XMQ_NAMESPACE" create deployment postgres --image=postgres:16-alpine
kubectl -n "$XMQ_NAMESPACE" set env deployment/postgres \
  POSTGRES_USER="$XMQ_DB_USER" POSTGRES_PASSWORD="$XMQ_DB_PASSWORD" POSTGRES_DB="$XMQ_DB_NAME"
kubectl -n "$XMQ_NAMESPACE" expose deployment postgres --port=5432
```

**Check.**

```bash
kubectl -n "$XMQ_NAMESPACE" get pods
kubectl -n "$XMQ_NAMESPACE" exec deploy/redis -- redis-cli ping
kubectl -n "$XMQ_NAMESPACE" exec deploy/postgres -- psql -U "$XMQ_DB_USER" -d "$XMQ_DB_NAME" -c 'select 1;'
```

**Expected result:** `redis` and `postgres` pods are `Running` `1/1`; Redis prints `PONG`; PostgreSQL prints one row with value `1`.

If you prefer the operator to own single-instance dependencies, skip these two Deployments and
set `spec.redis` and `spec.postgres` on the `XMQCluster` instead (with `redisURI` and
`databaseURI` empty and the `database` key in `xmq-credentials`). Neither form provides HA.

## 6. Create the CA, broker certificates and credentials

```bash
bash "${XMQ_SOURCE_DIR}/doc/Kubernetes/gen-certs.sh"
kubectl -n "$XMQ_NAMESPACE" create secret generic xmq-credentials \
  --from-literal=admin="$XMQ_ADMIN_PASSWORD" \
  --from-literal=cluster="$XMQ_CLUSTER_PASSWORD"
```

`gen-certs.sh` creates `xmq-ca` (key `ca.crt`) and `xmq-tls-0`, `xmq-tls-1`, `xmq-tls-2`
(keys `node.crt`, `node.key`). The operator expects exactly these names by default.

**Check.**

```bash
kubectl -n "$XMQ_NAMESPACE" get secrets
openssl x509 -in ~/k8s-certs/ca.crt -noout -subject -fingerprint -sha256
```

**Expected result:** five secrets exist in the namespace (`xmq-ca`, `xmq-tls-0`, `xmq-tls-1`, `xmq-tls-2`, `xmq-credentials`); the CA line prints `subject=CN=xmq-model-ca` and its SHA-256 fingerprint.

## 7. Install the operator

The chart installs the CRD, the RBAC and the manager as one release:

```bash
cd "${XMQ_SOURCE_DIR}/operator"
helm lint chart
helm install xmq-operator chart/ --namespace "$XMQ_OPERATOR_NS" --create-namespace \
  --set image.tag="$XMQ_VERSION"
```

Or apply the same three objects by hand:

```bash
cd "${XMQ_SOURCE_DIR}/operator"
make deploy                             # CRD + RBAC + manager
```

**Check.** The manager pod must be `Running` without restarts:

```bash
kubectl -n "$XMQ_OPERATOR_NS" get pods
kubectl -n "$XMQ_OPERATOR_NS" logs deploy/xmq-operator-controller-manager --tail=20
```

**Expected result:** the controller-manager pod is `Running` `1/1` with `0` restarts, and its log ends after the manager startup messages without errors.

## 8. Create the XMQCluster

Create the resource with the URIs of the dependencies. The DNS names assume namespace `xmq`;
adjust them if you chose another namespace.

```bash
cat > /tmp/xmqcluster.yaml <<EOF
apiVersion: xmq.sptk.net/v1
kind: XMQCluster
metadata:
  name: xmq
  namespace: $XMQ_NAMESPACE
spec:
  replicas: 3
  version: $XMQ_VERSION
  redisURI: redis://redis.$XMQ_NAMESPACE.svc.cluster.local:6379/0
  databaseURI: postgresql://$XMQ_DB_USER:$XMQ_DB_PASSWORD@postgres.$XMQ_NAMESPACE.svc.cluster.local:5432/$XMQ_DB_NAME
  caSecret: xmq-ca
  tlsSecretPrefix: xmq-tls
  credentialsSecret: xmq-credentials
EOF
kubectl apply -f /tmp/xmqcluster.yaml
```

**Check after about 60 seconds.** All conditions must be `True`:

```bash
kubectl -n "$XMQ_NAMESPACE" get xmqcluster xmq -o jsonpath={.status}
kubectl -n "$XMQ_NAMESPACE" get pods -o wide
kubectl -n "$XMQ_NAMESPACE" get job xmq-setup
```

**Expected result:** `readyReplicas: 3`, `StatefulSetReady=True`, `SetupComplete=True`,
`ClusterCredentialReady=True`, `Ready=True`; setup Job `Complete 1/1`.

## 9. Verify the cluster works

Probes and metrics (port `19185` avoids `19184`, which kind reserves for its host-port mapping):

```bash
kubectl -n "$XMQ_NAMESPACE" port-forward pod/xmq-0 19185:9184 >/tmp/pf.log 2>&1 &
PF=$!
sleep 2
curl -s -o /dev/null -w 'healthz=%{http_code}\n' http://127.0.0.1:19185/healthz
curl -s -o /dev/null -w 'readyz=%{http_code}\n'  http://127.0.0.1:19185/readyz
curl -s http://127.0.0.1:19185/metrics | head -5
kill "$PF"
```

**Expected result:** `healthz=200`, `readyz=200`, and the first metrics lines are Prometheus samples naming XMQ `1.2.4`. The operator also creates a PodDisruptionBudget and a headless
Service that resolves unready pods for cluster links:

```bash
kubectl -n "$XMQ_NAMESPACE" get pdb xmq
kubectl -n "$XMQ_NAMESPACE" get service xmq -o json | jq -r '.spec.publishNotReadyAddresses // false'
```

**Expected result:** with three replicas the budget shows `MIN AVAILABLE 2`, `MAX UNAVAILABLE N/A` and `ALLOWED DISRUPTIONS 1`. A one-replica cluster clears `minAvailable` and sets `MAX UNAVAILABLE 1` instead so a node can still be drained. The headless Service prints `true`; the NodePort service prints `false` because it serves clients:

```bash
kubectl -n "$XMQ_NAMESPACE" get service xmq-nodeport -o json | jq -r '.spec.publishNotReadyAddresses // false'
```

On rollout and node drain, `preStop` pauses 10 seconds for endpoints to withdraw before SIGTERM, and a 45-second grace period leaves 35 seconds for the broker to close connections. Readiness is the only probe that sees the cluster lease, so it goes to 503 before the shutdown starts; liveness stays on process liveliness to avoid restarting peers during a failover.

**Check.** Inter-node delivery (subscriber on `xmq-0`, publisher on `xmq-2`):

```bash
bash "${XMQ_SOURCE_DIR}/doc/Kubernetes/crossnode-test.sh"
```

**Expected result:** the subscriber output contains `[hello-from-pod2]` and `Received 1 message(s).`

**Check.** Identity survives a pod restart:

```bash
id_before=$(kubectl -n "$XMQ_NAMESPACE" exec xmq-0 -c xmq -- cat /etc/xmq/xmq_node.id)
kubectl -n "$XMQ_NAMESPACE" delete pod xmq-0 --wait=false
sleep 70
id_after=$(kubectl -n "$XMQ_NAMESPACE" exec xmq-0 -c xmq -- cat /etc/xmq/xmq_node.id)
echo "$id_before"; echo "$id_after"
kubectl -n "$XMQ_NAMESPACE" get pod xmq-0
kubectl -n "$XMQ_NAMESPACE" logs xmq-0 -c xmq | grep Rejoined
```

**Expected result:** the two GUIDs are identical, `xmq-0` is `Running 1/1` again, and the log line with `Rejoined` (for example `Rejoined the cluster through node [xmq-2].`) is printed.

## Scope

This operator automates CRD, workloads, a PodDisruptionBudget, graceful drain, static certificates and initial setup for XMQ 1.2.x from 1.2.1 onward, and ships as a Helm chart. When `spec.certManager` is set, it delegates certificate issuance and renewal to cert-manager: the operator creates a CA Certificate in `caSecret`, a namespace Issuer backed by that CA and one Certificate per broker pod, and the init container waits for cert-manager to write the key pairs.
The operator also rolls the StatefulSet automatically whenever a certificate Secret changes, including manually replaced Secrets without cert-manager. A change of `spec.version` within the 1.2 line is an ordered rolling upgrade inside the one-minor compatibility window: one pod is replaced at a time and each new pod must become Ready before the next, without scaling to 0. A rollback inside the window uses the same path; a jump outside the window keeps the safe full-stop sequence. It can optionally deploy single-instance Redis and PostgreSQL StatefulSets with
persistent storage (`spec.redis`, `spec.postgres`), but it does not provide HA for them: for HA
point the URIs at external services. It does not issue certificates without cert-manager or
upgrade across minor XMQ lines. The manual guide `doc/Kubernetes/KubernetesPilot-1.2.4.md` remains the
description of what happens underneath.
