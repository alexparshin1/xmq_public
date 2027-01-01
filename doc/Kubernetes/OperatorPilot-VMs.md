# XMQ operator on three Ubuntu VMs with k3s

A copy-and-paste walkthrough for testing the XMQ Kubernetes operator on real virtual machines
without prior Kubernetes knowledge. Every step ends with a **Proof of success** block: run it,
and do not continue until the stated result is visible.

Three VMs are recommended. Two VMs work for most of the guide, but the node-drain check needs
three so that one broker can be evicted while two keep running. Docker Desktop, kind and other
Docker-in-Docker tools are not needed: the three VMs are the Kubernetes cluster itself, running
the lightweight k3s distribution.

## Machines and network

Prepare three Ubuntu 24.04 LTS VMs on one network:

| Name | Role | Suggested size |
|---|---|---|
| `xmq-cp` | k3s server (control plane and workloads) and build machine | 4 vCPU, 8 GB RAM, 60 GB disk |
| `xmq-w1` | k3s agent (worker) | 2 vCPU, 4 GB RAM, 30 GB disk |
| `xmq-w2` | k3s agent (worker) | 2 vCPU, 4 GB RAM, 30 GB disk |

The examples below use these IP addresses. Replace them with the addresses of your VMs if they
differ:

| Name | Example IP |
|---|---|
| `xmq-cp` | `192.168.1.50` |
| `xmq-w1` | `192.168.1.51` |
| `xmq-w2` | `192.168.1.52` |

All commands run as your normal user unless they have `sudo`. Most commands run on `xmq-cp`;
commands meant for the two workers say so explicitly.

## 1. Prepare the three VMs

On **each** of the three VMs:

1. Set the hostname (use `xmq-cp`, `xmq-w1` or `xmq-w2` for the VM you are on):

   ```bash
   sudo hostnamectl set-hostname xmq-cp     # change to xmq-w1 or xmq-w2 on the workers
   ```

2. Put all three names in `/etc/hosts` so the VMs can reach each other by name. Edit the three
   addresses to match your network, then run this on all three VMs:

   ```bash
   sudo tee -a /etc/hosts >/dev/null <<'EOF'
   192.168.1.50 xmq-cp
   192.168.1.51 xmq-w1
   192.168.1.52 xmq-w2
   EOF
   ```

3. Install the basic tools:

   ```bash
   sudo apt update
   sudo apt install -y curl jq openssl ca-certificates
   ```

4. This is a lab cluster on a trusted network. If `ufw` is active, turn it off on the VMs (or
   allow k3s ports `6443/tcp`, `8472/udp`, `10250/tcp`):

   ```bash
   sudo ufw status
   sudo ufw disable        # only if the status above says "active"
   ```

**Proof of success.** On each VM:

```bash
hostname
getent hosts xmq-cp xmq-w1 xmq-w2
ping -c 1 xmq-w1
```

Expected: the hostname is `xmq-cp`, `xmq-w1` or `xmq-w2`; all three names resolve to the
addresses you entered; `ping` gets one reply.

## 2. Install k3s

### On `xmq-cp`

```bash
curl -sfL https://get.k3s.io | sh -s - server --write-kubeconfig-mode 644
mkdir -p ~/.kube
sudo cp /etc/rancher/k3s/k3s.yaml ~/.kube/config
sudo chown "$USER":"$USER" ~/.kube/config
echo 'export KUBECONFIG="$HOME/.kube/config"' >> ~/.bashrc
export KUBECONFIG="$HOME/.kube/config"
```

Read the join token and keep it for the next commands:

```bash
sudo cat /var/lib/rancher/k3s/server/node-token
```

**Proof of success (server only, before joining workers).**

```bash
sudo systemctl is-active k3s
kubectl get nodes
kubectl get storageclass
```

Expected: `active`; one node named `xmq-cp` in `Ready` state; a storage class named
`local-path` marked `(default)`.

### On `xmq-w1` and `xmq-w2`

Join each worker to the server. Paste the token printed above in place of `<token>`:

```bash
curl -sfL https://get.k3s.io | K3S_URL=https://xmq-cp:6443 K3S_TOKEN='<token>' sh -
```

**Proof of success (on each worker).**

```bash
sudo systemctl is-active k3s-agent
```

Expected: `active`.

### Final cluster proof (on `xmq-cp`)

Wait up to a minute, then:

```bash
kubectl get nodes -o wide
kubectl get pods -n kube-system
```

Expected: `xmq-cp`, `xmq-w1`, `xmq-w2` all `Ready`; k3s system pods are `Running` (some may be
`Completed` jobs).

## 3. Install tools and checkout the code

All remaining steps run on `xmq-cp` unless a step says otherwise.

### Docker

```bash
sudo apt install -y docker.io git
sudo usermod -aG docker "$USER"
```

Log out and log back in to the VM so the new group applies, then reconnect.

### Helm and Go

```bash
curl -fsSL -o /tmp/helm.tgz https://get.helm.sh/helm-v3.19.0-linux-amd64.tar.gz
tar -C /tmp -xzf /tmp/helm.tgz
sudo install -m 755 /tmp/linux-amd64/helm /usr/local/bin/helm

GO_VERSION=$(curl -fsSL 'https://go.dev/VERSION?m=text' | head -1)
curl -fsSL -o /tmp/go.tgz "https://go.dev/dl/${GO_VERSION}.linux-amd64.tar.gz"
sudo rm -rf /usr/local/go
sudo tar -C /usr/local -xzf /tmp/go.tgz
echo 'export PATH="$PATH:/usr/local/go/bin:$HOME/go/bin"' >> ~/.bashrc
source ~/.bashrc
```

### Repository

The operator and chart are on the development branch. If it has already been merged into the
default branch, clone without `-b ...`:

```bash
cd ~
git clone -b 2026-12-23-Kubernetes https://github.com/alexparshin1/xmq_public.git xmq_public
```

**Proof of success.**

```bash
docker info | grep 'Server Version'
helm version --short
go version
kubectl version --client
test -f ~/xmq_public/operator/Makefile && echo repo-ok
```

Expected: a Docker server version, Helm `v3.19.0...`, Go `go1.27...`, kubectl version, and
`repo-ok`.

## 4. Build the images and load them into all nodes

Create a private values file on `xmq-cp`. Change the three passwords if you like; they are used
in the next steps. XMQ's password policy requires at least 8 characters with lowercase and
uppercase letters, a digit and a punctuation character; the setup Job fails with
`Can't set the password` if the admin or cluster password does not meet it:

```bash
cat > ~/xmq-vm.env <<'EOF'
export XMQ_VERSION=1.2.4
export XMQ_SPTK_VERSION=5.6.26
export XMQ_NAMESPACE=xmq
export XMQ_OPERATOR_NS=xmq-operator-system
export XMQ_DB_USER=xmq
export XMQ_DB_NAME=xmq
export XMQ_DB_PASSWORD='Change-This-Database-Password1'
export XMQ_ADMIN_PASSWORD='Change-This-Admin-Password1'
export XMQ_CLUSTER_PASSWORD='Change-This-Cluster-Password1'
EOF
chmod 600 ~/xmq-vm.env
set -a; . ~/xmq-vm.env; set +a
```

### Build the XMQ broker and operator images

```bash
cd ~/xmq_public
docker build --no-cache --pull \
  --build-arg XMQ_VERSION="$XMQ_VERSION" \
  --build-arg SPTK_VERSION="$XMQ_SPTK_VERSION" \
  -t "alexeyparshin/xmq:$XMQ_VERSION" docker

cd operator
make build
make image IMG="xmq-operator:$XMQ_VERSION"
```

Also cache the dependency images used by managed Redis/PostgreSQL and init containers:

```bash
docker pull redis:8-alpine
docker pull postgres:16-alpine
docker pull alpine:3.20
```

**Proof of success.**

```bash
docker run --rm --entrypoint xmq_server "alexeyparshin/xmq:$XMQ_VERSION" --version
docker image inspect "xmq-operator:$XMQ_VERSION" >/dev/null && echo operator-image-ok
cd ~/xmq_public && helm lint operator/chart
helm template xmq-operator operator/chart --namespace "$XMQ_OPERATOR_NS" | grep -c '^kind:'
```

Expected: the `xmq_server` version line, `operator-image-ok`, Helm lint succeeds, and the count
is `5`.

### Copy the images to all three k3s nodes

k3s runs its own containerd, separate from Docker. Import the Docker images into containerd on
every node.

On `xmq-cp`:

```bash
cd /tmp
docker save "alexeyparshin/xmq:$XMQ_VERSION" -o xmq-broker.tar
docker save "xmq-operator:$XMQ_VERSION" -o xmq-operator.tar
docker save redis:8-alpine postgres:16-alpine alpine:3.20 -o xmq-deps.tar
sudo k3s ctr -n k8s.io images import /tmp/xmq-broker.tar
sudo k3s ctr -n k8s.io images import /tmp/xmq-operator.tar
sudo k3s ctr -n k8s.io images import /tmp/xmq-deps.tar
```

Copy the three tarballs to both workers (replace `$USER` if the worker user is different) and
import them there:

```bash
for host in xmq-w1 xmq-w2; do
  scp /tmp/xmq-broker.tar /tmp/xmq-operator.tar /tmp/xmq-deps.tar "$USER@$host:/tmp/"
  ssh "$host" 'for f in /tmp/xmq-broker.tar /tmp/xmq-operator.tar /tmp/xmq-deps.tar; do sudo k3s ctr -n k8s.io images import "$f"; done'
done
```

**Proof of success.** On each of the three VMs:

```bash
sudo k3s ctr -n k8s.io images ls -q | grep -E 'alexeyparshin/xmq:1.2.4|xmq-operator:1.2.4|redis:8-alpine|postgres:16-alpine|alpine:3.20'
```

Expected: five lines, one for each image. If `ssh` is not configured, copy the tarballs by any
method you like and run the three `sudo k3s ctr -n k8s.io images import` commands on the worker.

## 5. Create namespace, passwords and static certificates

On `xmq-cp`:

```bash
set -a; . ~/xmq-vm.env; set +a
cd ~/xmq_public

kubectl create namespace "$XMQ_NAMESPACE"
kubectl -n "$XMQ_NAMESPACE" create secret generic xmq-credentials \
  --from-literal=admin="$XMQ_ADMIN_PASSWORD" \
  --from-literal=cluster="$XMQ_CLUSTER_PASSWORD" \
  --from-literal=database="$XMQ_DB_PASSWORD"

bash doc/Kubernetes/gen-certs.sh
```

`gen-certs.sh` creates `xmq-ca` and `xmq-tls-0`, `xmq-tls-1`, `xmq-tls-2` in the `xmq` namespace.
Keep the namespace `xmq`: the certificate DNS names in this script are written for it.

**Proof of success.**

```bash
kubectl -n "$XMQ_NAMESPACE" get secret xmq-credentials xmq-ca xmq-tls-0 xmq-tls-1 xmq-tls-2
openssl x509 -in ~/k8s-certs/ca.crt -noout -subject -fingerprint -sha256
```

Expected: five secrets in `xmq`; `xmq-credentials` has 3 data keys; the CA line prints its
subject and fingerprint.

## 6. Install the operator with the Helm chart

```bash
set -a; . ~/xmq-vm.env; set +a
cd ~/xmq_public
helm install xmq-operator operator/chart \
  --namespace "$XMQ_OPERATOR_NS" --create-namespace \
  --set image.tag="$XMQ_VERSION"
```

**Proof of success.**

```bash
helm status xmq-operator -n "$XMQ_OPERATOR_NS" | head -8
kubectl -n "$XMQ_OPERATOR_NS" rollout status deploy/xmq-operator-controller-manager --timeout=120s
kubectl -n "$XMQ_OPERATOR_NS" get pods
kubectl get crd xmqclusters.xmq.sptk.net
```

Expected: Helm status shows `STATUS: deployed`; rollout status says
`deployment "xmq-operator-controller-manager" successfully rolled out`; the manager pod is
`Running` with `1/1` ready and no restarts; the CRD exists.

## 7. Create an XMQCluster with operator-managed Redis and PostgreSQL

The operator can create the two single-instance dependencies for you (no HA, persistent volume
per dependency). Apply this manifest on `xmq-cp`:

```bash
set -a; . ~/xmq-vm.env; set +a
cat > /tmp/xmqcluster.yaml <<EOF
apiVersion: xmq.sptk.net/v1
kind: XMQCluster
metadata:
  name: xmq
  namespace: $XMQ_NAMESPACE
spec:
  replicas: 3
  version: $XMQ_VERSION
  caSecret: xmq-ca
  tlsSecretPrefix: xmq-tls
  credentialsSecret: xmq-credentials
  redis:
    storageSize: 2Gi
  postgres:
    storageSize: 2Gi
EOF
kubectl apply -f /tmp/xmqcluster.yaml
```

The first start takes a few minutes: images start, Redis and PostgreSQL come up, the three
brokers start in order (`OrderedReady`), then the setup Job runs and the operator finishes the
credentials sync. Watch progress with:

```bash
kubectl -n "$XMQ_NAMESPACE" get pods -w
```

Stop watching with `Ctrl-C` once all pods show `Running` and `1/1` ready (setup Job may show
`Completed`).

**Proof of success.**

```bash
kubectl -n "$XMQ_NAMESPACE" get xmqcluster xmq -o jsonpath='{range .status.conditions[*]}{.type}={.status} {.message}{"\n"}{end}'
kubectl -n "$XMQ_NAMESPACE" get statefulsets,pods,jobs,pvc,svc -o wide
```

Expected conditions, all `True`:

```text
StatefulSetReady=True 3 of 3 brokers ready
UpgradeComplete=True all brokers run XMQ 1.2.4
SetupComplete=True initial accounts password setup
ClusterCredentialReady=True outgoing cluster links use the configured password
Ready=True cluster is serving clients with working cluster links
```

Expected objects: StatefulSets `xmq`, `xmq-redis`, `xmq-postgres`; pods `xmq-0`, `xmq-1`,
`xmq-2`, `xmq-redis-0`, `xmq-postgres-0` all `Running`; Job `xmq-setup` `Completed`; five PVCs
`Bound` (`config-xmq-0..2`, `data-xmq-redis-0`, `data-xmq-postgres-0`); Services `xmq`,
`xmq-nodeport`, `xmq-redis`, `xmq-postgres`.

## 8. Verify broker behaviour

Run all of this on `xmq-cp`.

### Probes, PDB and Services

```bash
kubectl -n "$XMQ_NAMESPACE" port-forward pod/xmq-0 19184:9184 >/tmp/pf.log 2>&1 &
PF=$!
sleep 2
curl -s -o /dev/null -w 'healthz=%{http_code}\n' http://127.0.0.1:19184/healthz
curl -s -o /dev/null -w 'readyz=%{http_code}\n'  http://127.0.0.1:19184/readyz
curl -s http://127.0.0.1:19184/metrics | head -5
kill "$PF"
kubectl -n "$XMQ_NAMESPACE" get pdb xmq
kubectl -n "$XMQ_NAMESPACE" get service xmq -o jsonpath='{.spec.publishNotReadyAddresses}{"\n"}'
kubectl -n "$XMQ_NAMESPACE" get service xmq-nodeport -o jsonpath='{.spec.publishNotReadyAddresses}{"\n"}'
```

**Proof of success:** `healthz=200`, `readyz=200`; metrics output starts with Prometheus lines;
PDB shows `MIN AVAILABLE 2`, `ALLOWED DISRUPTIONS 1`; the headless `xmq` Service prints `true`,
the `xmq-nodeport` Service prints `false`.

### Message across nodes

```bash
set -a; . ~/xmq-vm.env; set +a
bash doc/Kubernetes/crossnode-test.sh
```

**Proof of success:** the subscriber output at the end contains `hello-from-pod2`.

### Node identity survives a pod restart

```bash
set -a; . ~/xmq-vm.env; set +a
id_before=$(kubectl -n "$XMQ_NAMESPACE" exec xmq-0 -c xmq -- cat /etc/xmq/xmq_node.id)
kubectl -n "$XMQ_NAMESPACE" delete pod xmq-0
kubectl -n "$XMQ_NAMESPACE" rollout status statefulset/xmq --timeout=180s
id_after=$(kubectl -n "$XMQ_NAMESPACE" exec xmq-0 -c xmq -- cat /etc/xmq/xmq_node.id)
echo "before=$id_before"
echo "after=$id_after"
```

**Proof of success:** `before` and `after` are the same UUID, and `xmq-0` is `Running 1/1`
again.

### Drain one worker (three VMs only)

Check where the broker pods run:

```bash
kubectl -n "$XMQ_NAMESPACE" get pods -o wide
```

Pick a worker (`xmq-w1` or `xmq-w2`) that hosts one `xmq-*` pod. Drain it (this node's local
PVC will stay bound to that node, so after the check uncordon it to bring its pod back):

```bash
kubectl drain xmq-w1 --ignore-daemonsets --delete-emptydir-data --timeout=180s
kubectl -n "$XMQ_NAMESPACE" get pods -o wide
kubectl uncordon xmq-w1
kubectl -n "$XMQ_NAMESPACE" rollout status statefulset/xmq --timeout=180s
```

**Proof of success:** the drain command finishes (one broker was evicted, not all three,
because the PDB requires `MIN AVAILABLE 2`); after uncordon the StatefulSet rollout completes
and all three brokers are `Ready` again. Note: k3s `local-path` volumes are node-local; for a
real cluster use network storage so evicted pods can move to another node.

## 9. Optional: cert-manager certificates and automatic rotation

This section uses a second namespace so the first cluster stays intact. It needs outbound
internet on the workers to pull cert-manager images.

Install cert-manager:

```bash
kubectl apply -f https://github.com/cert-manager/cert-manager/releases/download/v1.19.1/cert-manager.yaml
kubectl -n cert-manager rollout status deploy/cert-manager --timeout=300s
```

Create a self-signed ClusterIssuer and a fresh cluster using it:

```bash
cat <<'EOF' | kubectl apply -f -
apiVersion: cert-manager.io/v1
kind: ClusterIssuer
metadata:
  name: xmq-selfsigned
spec:
  selfSigned: {}
EOF

set -a; . ~/xmq-vm.env; set +a
kubectl create namespace xmq-cert
kubectl -n xmq-cert create secret generic xmq-credentials \
  --from-literal=admin="$XMQ_ADMIN_PASSWORD" \
  --from-literal=cluster="$XMQ_CLUSTER_PASSWORD" \
  --from-literal=database="$XMQ_DB_PASSWORD"
cat > /tmp/xmqcluster-cert.yaml <<EOF
apiVersion: xmq.sptk.net/v1
kind: XMQCluster
metadata:
  name: xmq
  namespace: xmq-cert
spec:
  replicas: 3
  version: $XMQ_VERSION
  caSecret: xmq-ca
  tlsSecretPrefix: xmq-tls
  credentialsSecret: xmq-credentials
  redis:
    storageSize: 2Gi
  postgres:
    storageSize: 2Gi
  certManager:
    issuerKind: ClusterIssuer
    issuerName: xmq-selfsigned
EOF
kubectl apply -f /tmp/xmqcluster-cert.yaml
```

**Proof of success (wait until Ready):**

```bash
kubectl -n xmq-cert get certificates.cert-manager.io,issuers.cert-manager.io,secrets
kubectl -n xmq-cert get xmqcluster xmq -o jsonpath='{range .status.conditions[*]}{.type}={.status} {.message}{"\n"}{end}'
kubectl -n xmq-cert exec xmq-0 -c xmq -- sh -c 'openssl verify -CAfile /etc/xmq/certs/ca.crt /etc/xmq/certs/node.crt'
```

Expected: Certificates `xmq-ca`, `xmq-tls-0..2` and Issuer `xmq-ca` `True`; secrets
`xmq-ca`, `xmq-tls-0..2` exist; all conditions `True`; `openssl verify` prints `OK`.

Test automatic rotation. Delete one broker certificate Secret; cert-manager must reissue it and
the operator must change the certificate hash annotation and roll the pods:

```bash
h1=$(kubectl -n xmq-cert get sts xmq -o jsonpath='{.spec.template.metadata.annotations.xmq\.sptk\.net/certificate-hash}')
kubectl -n xmq-cert delete secret xmq-tls-0
sleep 25
h2=$(kubectl -n xmq-cert get sts xmq -o jsonpath='{.spec.template.metadata.annotations.xmq\.sptk\.net/certificate-hash}')
echo "before=$h1"
echo "after=$h2"
kubectl -n xmq-cert get secret xmq-tls-0
```

**Proof of success:** `xmq-tls-0` exists again, and `before` and `after` differ.

## 10. Optional: rolling version change and rollback

Versions inside the one-minor compatibility window (all `1.2.x` releases match) can share the
cluster during a rolling upgrade. The cluster from section 7 already runs the current 1.2.4;
to exercise the upgrade path, build and load the previous XMQ `1.2.3` (SPTK `5.6.25`), then
change `spec.version` on the first cluster. The StatefulSet updates the template in place and
replaces one pod at a time, waiting for each replacement to be Ready. Changing `spec.version`
back to `1.2.4` inside the window is a rolling rollback on the same path; a jump outside the
window keeps the safe full-stop sequence.

On `xmq-cp`:

```bash
cd ~/xmq_public
docker build --no-cache --pull \
  --build-arg XMQ_VERSION=1.2.3 --build-arg SPTK_VERSION=5.6.25 \
  -t alexeyparshin/xmq:1.2.3 docker
docker save alexeyparshin/xmq:1.2.3 -o /tmp/xmq-1.2.3.tar
sudo k3s ctr -n k8s.io images import /tmp/xmq-1.2.3.tar
for host in xmq-w1 xmq-w2; do
  scp /tmp/xmq-1.2.3.tar "$USER@$host:/tmp/"
  ssh "$host" 'sudo k3s ctr -n k8s.io images import /tmp/xmq-1.2.3.tar'
done
```

Then change the version and watch the ordered rolling replacement:

```bash
set -a; . ~/xmq-vm.env; set +a
kubectl -n "$XMQ_NAMESPACE" patch xmqcluster xmq --type=merge -p '{"spec":{"version":"1.2.3"}}'
sleep 5
kubectl -n "$XMQ_NAMESPACE" get sts xmq -o jsonpath='replicas={.spec.replicas} image={.spec.template.spec.containers[0].image}{"\n"}'
kubectl -n "$XMQ_NAMESPACE" rollout status statefulset/xmq --timeout=300s
kubectl -n "$XMQ_NAMESPACE" get xmqcluster xmq -o jsonpath='{range .status.conditions[*]}{.type}={.status} {.message}{"\n"}{end}'
```

Expected during the upgrade: `replicas=3` with the new image; `rollout status` reports pods
replaced one at a time, each replacement Ready before the next, while old and new pods serve
together. To roll back inside the window, patch `spec.version` back to
`1.2.4` and run the same commands.

**Proof of success:** `UpgradeComplete=True all brokers run XMQ 1.2.3`, `Ready=True`, all
three broker pods `Running` with image `alexeyparshin/xmq:1.2.3`; after rollback the same
conditions hold for `1.2.4`.

## 11. Cleanup

Remove the test resources when finished (the Helm release keeps the CRD by design):

```bash
helm uninstall xmq-operator -n xmq-operator-system --ignore-not-found
kubectl delete namespace xmq --ignore-not-found
kubectl delete namespace xmq-cert --ignore-not-found
kubectl delete clusterissuer xmq-selfsigned --ignore-not-found
kubectl delete crd xmqclusters.xmq.sptk.net --ignore-not-found
```

**Proof of success:**

```bash
kubectl get namespaces
kubectl get crd | grep xmqclusters || echo crd-removed
```

Expected: namespaces `xmq` and `xmq-cert` no longer listed; `crd-removed`.
