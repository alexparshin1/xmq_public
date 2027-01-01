package controllers

import (
	"context"
	"embed"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"

	certmanagerv1 "github.com/cert-manager/cert-manager/pkg/apis/certmanager/v1"
	appsv1 "k8s.io/api/apps/v1"
	batchv1 "k8s.io/api/batch/v1"
	corev1 "k8s.io/api/core/v1"
	policyv1 "k8s.io/api/policy/v1"
	apierrors "k8s.io/apimachinery/pkg/api/errors"
	"k8s.io/apimachinery/pkg/api/resource"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/runtime"
	"k8s.io/apimachinery/pkg/types"
	"k8s.io/apimachinery/pkg/util/intstr"
	"k8s.io/client-go/rest"
	ctrl "sigs.k8s.io/controller-runtime"
	"sigs.k8s.io/controller-runtime/pkg/client"
	"sigs.k8s.io/controller-runtime/pkg/envtest"
	"sigs.k8s.io/controller-runtime/pkg/log/zap"

	xmqv1 "xmq.sptk.net/operator/api/v1"
)

// envtestAPI is the config of the API server started by TestMain.
var envtestAPI *rest.Config

// TestMain starts one envtest API server for the whole package. The CRD directory is the
// same one installed on a real cluster, so spec defaults (replicas, enablePersistence)
// and required fields behave as in production. Reconcile is called directly, without a
// manager, so no background loop mutates objects a test asserts on.
func TestMain(m *testing.M) {
	ctrl.SetLogger(zap.New(zap.UseDevMode(true)))

	crds, err := certManagerCRDDir()
	if err != nil {
		fmt.Fprintf(os.Stderr, "cannot unpack the cert-manager CRDs: %v\n", err)
		os.Exit(1)
	}
	environment := &envtest.Environment{
		// cert-manager's CRDs are needed because the cert-manager tests create
		// Certificate objects through the API server; the typed client alone is
		// not enough, the server must know the kind.
		CRDDirectoryPaths: []string{"../config/crd/bases", crds},
	}
	cfg, err := environment.Start()
	if err != nil {
		fmt.Fprintf(os.Stderr, "envtest API server did not start: %v\n", err)
		os.Exit(1)
	}
	envtestAPI = cfg

	code := m.Run()

	if err := environment.Stop(); err != nil {
		fmt.Fprintf(os.Stderr, "envtest shutdown failed: %v\n", err)
		code = 1
	}
	os.Exit(code)
}

// certManagerCRDDir unpacks the cert-manager CRDs the tests need into a
// directory envtest can read. The files are embedded at build time so the
// tests do not depend on a network fetch or a pre-downloaded copy.
//
//go:embed testdata/crds
var certManagerCRDs embed.FS

func certManagerCRDDir() (string, error) {
	dir, err := os.MkdirTemp("", "xmq-cert-manager-crds")
	if err != nil {
		return "", err
	}
	entries, err := certManagerCRDs.ReadDir("testdata/crds")
	if err != nil {
		return "", err
	}
	for _, entry := range entries {
		data, err := certManagerCRDs.ReadFile("testdata/crds/" + entry.Name())
		if err != nil {
			return "", err
		}
		if err := os.WriteFile(filepath.Join(dir, entry.Name()), data, 0o644); err != nil {
			return "", err
		}
	}
	return dir, nil
}

var testScheme = func() *runtime.Scheme {
	s := runtime.NewScheme()
	for _, add := range []func(*runtime.Scheme) error{
		xmqv1.AddToScheme, corev1.AddToScheme, appsv1.AddToScheme, batchv1.AddToScheme,
		policyv1.AddToScheme, certmanagerv1.AddToScheme,
	} {
		if err := add(s); err != nil {
			panic(err)
		}
	}
	return s
}()

// newTestClient returns a client bound to the envtest API server.
func newTestClient(t *testing.T) client.Client {
	t.Helper()
	c, err := client.New(envtestAPI, client.Options{Scheme: testScheme})
	if err != nil {
		t.Fatalf("cannot create a test client for the envtest API server: %v", err)
	}
	return c
}

// reconcileOnce runs one Reconcile pass and fails the test on error.
func reconcileOnce(t *testing.T, c client.Client, cluster *xmqv1.XMQCluster) {
	t.Helper()
	// envtest has no informer cache, so the direct client and the cached one
	// are the same object here.
	r := &XMQClusterReconciler{Client: c, Scheme: testScheme, Direct: c}
	key := types.NamespacedName{Name: cluster.Name, Namespace: cluster.Namespace}
	if _, err := r.Reconcile(context.Background(), ctrl.Request{NamespacedName: key}); err != nil {
		t.Fatalf("Reconcile of XMQCluster %s: %v", key, err)
	}
}

// testCluster is a spec that passes CRD validation; secrets and external services are
// never contacted by the parts of Reconcile these tests exercise.
func testCluster(name, version string, replicas int32) *xmqv1.XMQCluster {
	return &xmqv1.XMQCluster{
		ObjectMeta: metav1.ObjectMeta{Name: name, Namespace: "default"},
		Spec: xmqv1.XMQClusterSpec{
			Replicas:          replicas,
			Version:           version,
			RedisURI:          "redis://redis.default.svc:6379/0",
			DatabaseURI:       "postgresql://xmq@postgres.default.svc:5432/xmq",
			CASecret:          "xmq-ca",
			TLSSecretPrefix:   name + "-tls",
			CredentialsSecret: name + "-credentials",
		},
	}
}

// createCluster stores the object through the API server so CRD defaults apply, then
// re-reads it: the defaults are part of what the tests below assert on.
func createCluster(t *testing.T, c client.Client, cluster *xmqv1.XMQCluster) *xmqv1.XMQCluster {
	t.Helper()
	if err := c.Create(context.Background(), cluster); err != nil {
		t.Fatalf("cannot create XMQCluster %s: %v", client.ObjectKeyFromObject(cluster), err)
	}
	t.Cleanup(func() {
		if err := c.Delete(context.Background(), cluster); err != nil {
			fmt.Fprintf(os.Stderr, "cannot delete XMQCluster %s: %v\n",
				client.ObjectKeyFromObject(cluster), err)
		}
	})
	stored := &xmqv1.XMQCluster{}
	key := types.NamespacedName{Name: cluster.Name, Namespace: cluster.Namespace}
	if err := c.Get(context.Background(), key, stored); err != nil {
		t.Fatalf("cannot read back XMQCluster %s: %v", key, err)
	}
	return stored
}

func getOrFail(t *testing.T, c client.Client, key types.NamespacedName, obj client.Object) {
	t.Helper()
	if err := c.Get(context.Background(), key, obj); err != nil {
		t.Fatalf("cannot read %T %s: %v", obj, key, err)
	}
}

func findCondition(conditions []metav1.Condition, kind string) *metav1.Condition {
	for i := range conditions {
		if conditions[i].Type == kind {
			return &conditions[i]
		}
	}
	return nil
}

func contains(haystack, needle string) bool {
	return strings.Contains(haystack, needle)
}

func TestSupportedVersion(t *testing.T) {
	for version, want := range map[string]bool{
		"1.2.1":  true,
		"1.2.4":  true,
		"1.2.10": true,
		"1.2.0":  false,
		"1.3.0":  false,
		"2.0.0":  false,
		"1.2":    false,
	} {
		if got := supportedVersion(version); got != want {
			t.Errorf("supportedVersion(%q) = %v; want %v", version, got, want)
		}
	}
}

func TestUnsupportedVersionIsRefused(t *testing.T) {
	c := newTestClient(t)
	cluster := createCluster(t, c, testCluster("xmq-bad", "1.2.0", 0))

	reconcileOnce(t, c, cluster)

	stored := &xmqv1.XMQCluster{}
	getOrFail(t, c, types.NamespacedName{Name: "xmq-bad", Namespace: "default"}, stored)
	condition := findCondition(stored.Status.Conditions, "Ready")
	if condition == nil {
		t.Fatalf("XMQCluster xmq-bad status.conditions has no Ready condition")
	}
	if condition.Status != metav1.ConditionFalse {
		t.Errorf("XMQCluster xmq-bad Ready status = %s; want False", condition.Status)
	}
	// The message must name both the rejected version and the supported one.
	for _, want := range []string{"1.2.0", "1.2.1"} {
		if !contains(condition.Message, want) {
			t.Errorf("XMQCluster xmq-bad Ready message %q does not name %s", condition.Message, want)
		}
	}
	// A refused version must not produce any workload.
	sts := &appsv1.StatefulSet{}
	err := c.Get(context.Background(), types.NamespacedName{Name: "xmq-bad", Namespace: "default"}, sts)
	if err == nil {
		t.Errorf("XMQCluster xmq-bad with unsupported version has a StatefulSet; want none")
	}
	if !apierrors.IsNotFound(err) {
		t.Errorf("StatefulSet xmq-bad lookup error = %v; want NotFound", err)
	}
}

func TestDefaultReplicasConfigsServicesPDBStatefulSet(t *testing.T) {
	c := newTestClient(t)
	cluster := createCluster(t, c, testCluster("xmq-default", "1.2.1", 0))
	if cluster.Spec.Replicas != 3 {
		t.Fatalf("CRD default for XMQCluster xmq-default spec.replicas = %d; want 3", cluster.Spec.Replicas)
	}

	reconcileOnce(t, c, cluster)
	key := types.NamespacedName{Name: "xmq-default", Namespace: "default"}

	// ConfigMap <name>-configs: xmq-0..2.conf, each valid JSON with its own node name.
	cm := &corev1.ConfigMap{}
	getOrFail(t, c, types.NamespacedName{Name: "xmq-default-configs", Namespace: "default"}, cm)
	if len(cm.Data) != 3 {
		t.Fatalf("ConfigMap xmq-default-configs has %d keys; want 3", len(cm.Data))
	}
	for i := int32(0); i < 3; i++ {
		name := fmt.Sprintf("xmq-%d.conf", i)
		text, ok := cm.Data[name]
		if !ok {
			t.Fatalf("ConfigMap xmq-default-configs has no key %s", name)
		}
		var config map[string]any
		if err := json.Unmarshal([]byte(text), &config); err != nil {
			t.Fatalf("ConfigMap xmq-default-configs key %s is not valid JSON: %v", name, err)
		}
		thisNode, _ := config["cluster"].(map[string]any)["this_node"].(map[string]any)
		if thisNode == nil {
			t.Fatalf("config %s has no cluster.this_node object", name)
		}
		if got := thisNode["node_name"]; got != fmt.Sprintf("xmq-default-%d", i) {
			t.Errorf("config %s cluster.this_node.node_name = %v; want xmq-default-%d", name, got, i)
		}
	}

	// Headless Service publishes not-ready addresses; the NodePort one must not.
	headless := &corev1.Service{}
	getOrFail(t, c, key, headless)
	if !headless.Spec.PublishNotReadyAddresses {
		t.Errorf("Service xmq-default publishNotReadyAddresses = false; want true")
	}
	nodeport := &corev1.Service{}
	getOrFail(t, c, types.NamespacedName{Name: "xmq-default-nodeport", Namespace: "default"}, nodeport)
	if nodeport.Spec.PublishNotReadyAddresses {
		t.Errorf("Service xmq-default-nodeport publishNotReadyAddresses = true; want false")
	}
	if nodeport.Spec.Type != corev1.ServiceTypeNodePort {
		t.Errorf("Service xmq-default-nodeport type = %s; want NodePort", nodeport.Spec.Type)
	}

	// replicas=3 -> minAvailable=2.
	pdb := &policyv1.PodDisruptionBudget{}
	getOrFail(t, c, key, pdb)
	if pdb.Spec.MinAvailable == nil {
		t.Fatalf("PodDisruptionBudget xmq-default minAvailable is nil; want 2")
	}
	if want := intstr.FromInt32(2); *pdb.Spec.MinAvailable != want {
		t.Errorf("PodDisruptionBudget xmq-default minAvailable = %s; want 2", pdb.Spec.MinAvailable.String())
	}
	if pdb.Spec.MaxUnavailable != nil {
		t.Errorf("PodDisruptionBudget xmq-default maxUnavailable = %s; want nil", pdb.Spec.MaxUnavailable.String())
	}

	assertStatefulSet(t, c, key, 3)
}

func TestSingleReplicaPDBUsesMaxUnavailable(t *testing.T) {
	c := newTestClient(t)
	cluster := createCluster(t, c, testCluster("xmq-one", "1.2.1", 1))

	reconcileOnce(t, c, cluster)
	key := types.NamespacedName{Name: "xmq-one", Namespace: "default"}

	pdb := &policyv1.PodDisruptionBudget{}
	getOrFail(t, c, key, pdb)
	if pdb.Spec.MinAvailable != nil {
		t.Errorf("PodDisruptionBudget xmq-one minAvailable = %s; want nil", pdb.Spec.MinAvailable.String())
	}
	if pdb.Spec.MaxUnavailable == nil {
		t.Fatalf("PodDisruptionBudget xmq-one maxUnavailable is nil; want 1")
	}
	if want := intstr.FromInt32(1); *pdb.Spec.MaxUnavailable != want {
		t.Errorf("PodDisruptionBudget xmq-one maxUnavailable = %s; want 1", pdb.Spec.MaxUnavailable.String())
	}
}

func TestStatefulSetPodSpec(t *testing.T) {
	c := newTestClient(t)
	cluster := createCluster(t, c, testCluster("xmq-pod", "1.2.1", 2))

	reconcileOnce(t, c, cluster)
	key := types.NamespacedName{Name: "xmq-pod", Namespace: "default"}

	assertStatefulSet(t, c, key, 2)
}

// TestCertManagerCertificatesAndInitGate checks that spec.certManager makes the
// operator create a CA Certificate in caSecret, a namespace Issuer backed by
// that CA, and one Certificate per pod signed by the namespace Issuer; and that
// the init container waits for cert-manager's tls.crt/tls.key instead of
// copying gen-certs.sh's node.crt/node.key and never mounts the CA private key.
func TestCertManagerCertificatesAndInitGate(t *testing.T) {
	c := newTestClient(t)
	cluster := testCluster("xmq-cm", "1.2.1", 3)
	cluster.Spec.TLSSecretPrefix = "xmq-node-tls"
	cluster.Spec.CertManager = &xmqv1.CertManagerOptions{
		IssuerKind: "ClusterIssuer",
		IssuerName: "xmq-ca-issuer",
	}
	cluster = createCluster(t, c, cluster)

	reconcileOnce(t, c, cluster)

	// One CA Certificate in caSecret: it must be a CA certificate (certsign
	// usages), issued through the configured issuer, and its key pair lands in
	// the Secret the pods mount as their trust anchor.
	ca := &certmanagerv1.Certificate{}
	getOrFail(t, c, types.NamespacedName{Name: "xmq-cm-ca", Namespace: "default"}, ca)
	if !ca.Spec.IsCA {
		t.Errorf("Certificate xmq-cm-ca isCA = false; want true")
	}
	if ca.Spec.SecretName != "xmq-ca" {
		t.Errorf("Certificate xmq-cm-ca secretName = %s; want xmq-ca", ca.Spec.SecretName)
	}
	if ca.Spec.IssuerRef.Name != "xmq-ca-issuer" || ca.Spec.IssuerRef.Kind != "ClusterIssuer" {
		t.Errorf("Certificate xmq-cm-ca issuerRef = %s/%s; want ClusterIssuer/xmq-ca-issuer",
			ca.Spec.IssuerRef.Kind, ca.Spec.IssuerRef.Name)
	}
	var hasCertSign bool
	for _, usage := range ca.Spec.Usages {
		if usage == certmanagerv1.UsageCertSign {
			hasCertSign = true
		}
	}
	if !hasCertSign {
		t.Errorf("Certificate xmq-cm-ca has no certsign usage; want the CA key to be usable for signing")
	}

	// The namespace Issuer the pod Certificates reference, backed by the CA
	// Secret the CA Certificate fills.
	caIssuer := &certmanagerv1.Issuer{}
	getOrFail(t, c, types.NamespacedName{Name: "xmq-cm-ca", Namespace: "default"}, caIssuer)
	if caIssuer.Spec.CA == nil {
		t.Fatalf("Issuer xmq-cm-ca has no ca config; want spec.ca.secretName=xmq-ca")
	}
	if caIssuer.Spec.CA.SecretName != "xmq-ca" {
		t.Errorf("Issuer xmq-cm-ca spec.ca.secretName = %s; want xmq-ca", caIssuer.Spec.CA.SecretName)
	}

	// Three pod Certificates whose SecretName follows tlsSecretPrefix, as the
	// pods mount, each signed by the namespace CA Issuer so they chain to the
	// CA certificate the pods trust.
	wantNames := []string{
		"xmq-cm-0.xmq-cm.default.svc.cluster.local",
		"xmq-cm-0.xmq-cm.default.svc",
		"xmq-cm-1.xmq-cm.default.svc.cluster.local",
		"xmq-cm-1.xmq-cm.default.svc",
		"xmq-cm-2.xmq-cm.default.svc.cluster.local",
		"xmq-cm-2.xmq-cm.default.svc",
	}
	seen := map[string]bool{}
	for i := int32(0); i < 3; i++ {
		cert := &certmanagerv1.Certificate{}
		getOrFail(t, c, types.NamespacedName{Name: fmt.Sprintf("xmq-cm-tls-%d", i), Namespace: "default"}, cert)
		if cert.Spec.SecretName != fmt.Sprintf("xmq-node-tls-%d", i) {
			t.Errorf("Certificate xmq-cm-tls-%d secretName = %s; want xmq-node-tls-%d", i, cert.Spec.SecretName, i)
		}
		if cert.Spec.IsCA {
			t.Errorf("Certificate xmq-cm-tls-%d isCA = true; want false", i)
		}
		if cert.Spec.IssuerRef.Name != "xmq-cm-ca" || cert.Spec.IssuerRef.Kind != "Issuer" ||
			cert.Spec.IssuerRef.Group != "cert-manager.io" {
			t.Errorf("Certificate xmq-cm-tls-%d issuerRef = %s/%s/%s; want Issuer/xmq-cm-ca/cert-manager.io",
				i, cert.Spec.IssuerRef.Group, cert.Spec.IssuerRef.Kind, cert.Spec.IssuerRef.Name)
		}
		for _, name := range cert.Spec.DNSNames {
			seen[name] = true
		}
	}
	for _, name := range wantNames {
		if !seen[name] {
			t.Errorf("no Certificate DNSNames contain %s", name)
		}
	}

	// The init container must wait for cert-manager and copy tls.crt/tls.key.
	sts := &appsv1.StatefulSet{}
	getOrFail(t, c, types.NamespacedName{Name: "xmq-cm", Namespace: "default"}, sts)
	init := findContainer(t, sts.Spec.Template.Spec.InitContainers, "init")
	script := strings.Join(init.Args, "\n")
	for _, want := range []string{"/ca/tls.crt", "/tls/$ordinal/tls.key", "sleep 2"} {
		if !contains(script, want) {
			t.Errorf("init container script does not contain %q", want)
		}
	}
	if !contains(script, "/ca/tls.crt /etc/xmq/certs/ca.crt") {
		t.Errorf("init container script does not copy the CA from /ca/tls.crt")
	}
	var envNames []string
	for _, env := range init.Env {
		envNames = append(envNames, env.Name)
	}
	if !contains(strings.Join(envNames, ","), "XMQ_CERT_MANAGER") {
		t.Errorf("init container has no XMQ_CERT_MANAGER env; want it set for cert-manager gating")
	}

	// The CA Secret also holds the CA private key; the pod volume must project
	// only tls.crt so no pod can read the CA key.
	var caVolume *corev1.Volume
	for i := range sts.Spec.Template.Spec.Volumes {
		if sts.Spec.Template.Spec.Volumes[i].Name == "ca" {
			caVolume = &sts.Spec.Template.Spec.Volumes[i]
			break
		}
	}
	if caVolume == nil || caVolume.Secret == nil {
		t.Fatalf("StatefulSet xmq-cm has no secret volume ca")
	}
	if caVolume.Secret.SecretName != "xmq-ca" {
		t.Errorf("StatefulSet ca volume secretName = %s; want xmq-ca", caVolume.Secret.SecretName)
	}
	if len(caVolume.Secret.Items) != 1 || caVolume.Secret.Items[0].Key != "tls.crt" ||
		caVolume.Secret.Items[0].Path != "tls.crt" {
		t.Errorf("StatefulSet ca volume items = %+v; want only tls.crt mapped to tls.crt (no tls.key)", caVolume.Secret.Items)
	}
}

// TestCertificateSecretChangeRollsStatefulSet checks that the StatefulSet pod
// template tracks a hash of the certificate Secrets: when cert-manager renews
// a Secret or an operator replaces it by hand, the annotation changes and the
// StatefulSet controller rolls the pods in order to pick up the new files. An
// unrelated Secret change must not roll the cluster.
func TestCertificateSecretChangeRollsStatefulSet(t *testing.T) {
	c := newTestClient(t)
	cluster := testCluster("xmq-rot", "1.2.1", 2)
	cluster.Spec.CASecret = "xmq-rot-ca"
	cluster = createCluster(t, c, cluster)

	makeSecret := func(name string, data map[string][]byte) *corev1.Secret {
		t.Helper()
		secret := &corev1.Secret{
			ObjectMeta: metav1.ObjectMeta{Name: name, Namespace: "default"},
			Data:       data,
		}
		if err := c.Create(context.Background(), secret); err != nil {
			t.Fatalf("cannot create Secret %s: %v", name, err)
		}
		return secret
	}
	caSecret := makeSecret("xmq-rot-ca", map[string][]byte{
		"ca.crt": []byte("old-ca"),
	})
	podSecret := makeSecret("xmq-rot-tls-0", map[string][]byte{
		"node.crt": []byte("old-node"),
		"node.key": []byte("old-key"),
	})
	makeSecret("xmq-rot-tls-1", map[string][]byte{
		"node.crt": []byte("old-node-1"),
		"node.key": []byte("old-key-1"),
	})
	otherSecret := makeSecret("unrelated-secret", map[string][]byte{"value": []byte("one")})

	reconcileOnce(t, c, cluster)

	sts := &appsv1.StatefulSet{}
	key := types.NamespacedName{Name: "xmq-rot", Namespace: "default"}
	getOrFail(t, c, key, sts)
	hash := sts.Spec.Template.Annotations[certHashAnnotation]
	if hash == "" {
		t.Fatalf("StatefulSet xmq-rot pod template has no %s annotation", certHashAnnotation)
	}

	// A Secret consumed by the cluster maps to the cluster's reconcile request;
	// an unrelated Secret does not.
	r := &XMQClusterReconciler{Client: c, Scheme: testScheme, Direct: c}
	for _, secret := range []*corev1.Secret{podSecret, caSecret} {
		requests := r.mapCertificateSecret(context.Background(), secret)
		if len(requests) != 1 || requests[0].NamespacedName != key {
			t.Errorf("mapCertificateSecret(%s) = %v; want one request for %s", secret.Name, requests, key)
		}
	}
	if requests := r.mapCertificateSecret(context.Background(), otherSecret); len(requests) != 0 {
		t.Errorf("mapCertificateSecret(%s) = %v; want no requests", otherSecret.Name, requests)
	}

	// A renewed pod certificate changes the annotation and therefore the pods.
	podSecret.Data["node.crt"] = []byte("new-node")
	if err := c.Update(context.Background(), podSecret); err != nil {
		t.Fatalf("cannot update Secret %s: %v", podSecret.Name, err)
	}
	reconcileOnce(t, c, cluster)
	getOrFail(t, c, key, sts)
	if got := sts.Spec.Template.Annotations[certHashAnnotation]; got == hash {
		t.Errorf("StatefulSet xmq-rot certificate hash = %s after pod Secret change; want a new hash", got)
	} else {
		hash = got
	}

	// A new CA certificate changes it too.
	caSecret.Data["ca.crt"] = []byte("new-ca")
	if err := c.Update(context.Background(), caSecret); err != nil {
		t.Fatalf("cannot update Secret %s: %v", caSecret.Name, err)
	}
	reconcileOnce(t, c, cluster)
	getOrFail(t, c, key, sts)
	if got := sts.Spec.Template.Annotations[certHashAnnotation]; got == hash {
		t.Errorf("StatefulSet xmq-rot certificate hash = %s after CA Secret change; want a new hash", got)
	} else {
		hash = got
	}

	// A change to an unrelated Secret must leave the annotation alone.
	otherSecret.Data["value"] = []byte("two")
	if err := c.Update(context.Background(), otherSecret); err != nil {
		t.Fatalf("cannot update Secret %s: %v", otherSecret.Name, err)
	}
	reconcileOnce(t, c, cluster)
	getOrFail(t, c, key, sts)
	if got := sts.Spec.Template.Annotations[certHashAnnotation]; got != hash {
		t.Errorf("StatefulSet xmq-rot certificate hash = %s after unrelated Secret change; want %s", got, hash)
	}
}

func TestVersionsCompatible(t *testing.T) {
	for _, tc := range []struct {
		first, second string
		want          bool
	}{
		{"1.2.1", "1.2.1", true},
		{"1.2.1", "1.2.4", true},
		{"1.2.5", "1.3.0", true},
		{"1.3.0", "1.2.5", true},
		{"1.2.5", "1.4.0", false},
		{"1.2.5", "2.2.5", false},
		{"1.2.5", "not-a-version", false},
		{"", "1.2.5", false},
	} {
		if got := versionsCompatible(tc.first, tc.second); got != tc.want {
			t.Errorf("versionsCompatible(%q, %q) = %v; want %v", tc.first, tc.second, got, tc.want)
		}
	}
}

// TestCompatibleVersionUpgradeRollsWithoutStoppingAll checks that changing
// spec.version inside the one-minor compatibility window updates the
// StatefulSet template in place: replicas stay at the desired count, the
// ordered rolling UpdateStrategy replaces one pod at a time, and
// UpgradeComplete stays False until every pod reports the new version. A
// rollback inside the window takes the same rolling path.
func TestCompatibleVersionUpgradeRollsWithoutStoppingAll(t *testing.T) {
	c := newTestClient(t)
	cluster := createCluster(t, c, testCluster("xmq-up", "1.2.1", 2))
	key := types.NamespacedName{Name: "xmq-up", Namespace: "default"}

	reconcileOnce(t, c, cluster)
	sts := &appsv1.StatefulSet{}
	getOrFail(t, c, key, sts)
	if got := findContainer(t, sts.Spec.Template.Spec.Containers, "xmq").Image; got != "alexeyparshin/xmq:1.2.1" {
		t.Fatalf("StatefulSet xmq-up xmq image = %s; want alexeyparshin/xmq:1.2.1", got)
	}
	if got := sts.Annotations[versionAnnotation]; got != "1.2.1" {
		t.Fatalf("StatefulSet xmq-up version annotation = %q; want 1.2.1", got)
	}
	if sts.Spec.UpdateStrategy.Type != appsv1.RollingUpdateStatefulSetStrategyType {
		t.Errorf("StatefulSet xmq-up UpdateStrategy = %s; want RollingUpdate", sts.Spec.UpdateStrategy.Type)
	}

	getOrFail(t, c, key, cluster)
	cluster.Spec.Version = "1.2.4"
	if err := c.Update(context.Background(), cluster); err != nil {
		t.Fatalf("cannot update XMQCluster xmq-up: %v", err)
	}

	// Inside the compatibility window the template changes in place; replicas stay.
	reconcileOnce(t, c, cluster)
	getOrFail(t, c, key, sts)
	if sts.Spec.Replicas == nil || *sts.Spec.Replicas != 2 {
		t.Fatalf("StatefulSet xmq-up replicas = %v; want 2 during a rolling upgrade", sts.Spec.Replicas)
	}
	if got := findContainer(t, sts.Spec.Template.Spec.Containers, "xmq").Image; got != "alexeyparshin/xmq:1.2.4" {
		t.Errorf("StatefulSet xmq-up image = %s; want alexeyparshin/xmq:1.2.4", got)
	}
	if got := sts.Annotations[versionAnnotation]; got != "1.2.4" {
		t.Errorf("StatefulSet xmq-up version annotation = %q; want 1.2.4", got)
	}
	upgrading := &xmqv1.XMQCluster{}
	getOrFail(t, c, key, upgrading)
	if cond := findCondition(upgrading.Status.Conditions, "UpgradeComplete"); cond == nil || cond.Status != metav1.ConditionFalse {
		t.Errorf("XMQCluster xmq-up UpgradeComplete condition = %v; want False while pods still roll", cond)
	}

	// One pod has been replaced and is Ready; the second is still old.
	sts.Status.Replicas = 2
	sts.Status.ReadyReplicas = 1
	sts.Status.UpdatedReplicas = 1
	sts.Status.ObservedGeneration = sts.Generation
	if err := c.Status().Update(context.Background(), sts); err != nil {
		t.Fatalf("cannot update StatefulSet xmq-up status: %v", err)
	}
	reconcileOnce(t, c, cluster)
	getOrFail(t, c, key, upgrading)
	if cond := findCondition(upgrading.Status.Conditions, "UpgradeComplete"); cond == nil || cond.Status != metav1.ConditionFalse {
		t.Errorf("XMQCluster xmq-up UpgradeComplete condition = %v; want False with one pod updated", cond)
	}
	if cond := findCondition(upgrading.Status.Conditions, "Ready"); cond == nil || cond.Status != metav1.ConditionFalse {
		t.Errorf("XMQCluster xmq-up Ready condition = %v; want False while only one pod is Ready", cond)
	}

	// All pods now run the new version and are Ready.
	sts.Status.Replicas = 2
	sts.Status.ReadyReplicas = 2
	sts.Status.UpdatedReplicas = 2
	sts.Status.ObservedGeneration = sts.Generation
	if err := c.Status().Update(context.Background(), sts); err != nil {
		t.Fatalf("cannot update StatefulSet xmq-up ready status: %v", err)
	}
	reconcileOnce(t, c, cluster)
	getOrFail(t, c, key, upgrading)
	if cond := findCondition(upgrading.Status.Conditions, "UpgradeComplete"); cond == nil || cond.Status != metav1.ConditionTrue {
		t.Errorf("XMQCluster xmq-up UpgradeComplete condition = %v; want True after all pods run 1.2.4", cond)
	}

	// Rollback inside the window is the same rolling path, never a scale to zero.
	getOrFail(t, c, key, cluster)
	cluster.Spec.Version = "1.2.1"
	if err := c.Update(context.Background(), cluster); err != nil {
		t.Fatalf("cannot update XMQCluster xmq-up for rollback: %v", err)
	}
	reconcileOnce(t, c, cluster)
	getOrFail(t, c, key, sts)
	if sts.Spec.Replicas == nil || *sts.Spec.Replicas != 2 {
		t.Errorf("StatefulSet xmq-up replicas = %v after rollback; want 2", sts.Spec.Replicas)
	}
	if got := findContainer(t, sts.Spec.Template.Spec.Containers, "xmq").Image; got != "alexeyparshin/xmq:1.2.1" {
		t.Errorf("StatefulSet xmq-up image = %s after rollback; want alexeyparshin/xmq:1.2.1", got)
	}
	if got := sts.Annotations[versionAnnotation]; got != "1.2.1" {
		t.Errorf("StatefulSet xmq-up version annotation = %q after rollback; want 1.2.1", got)
	}
	getOrFail(t, c, key, upgrading)
	if cond := findCondition(upgrading.Status.Conditions, "UpgradeComplete"); cond == nil || cond.Status != metav1.ConditionFalse {
		t.Errorf("XMQCluster xmq-up UpgradeComplete condition = %v after rollback; want False until pods are back on 1.2.1", cond)
	}

	// An image change in the same version stays a normal rolling update.
	getOrFail(t, c, key, cluster)
	cluster.Spec.Image = "registry.example/xmq:custom"
	if err := c.Update(context.Background(), cluster); err != nil {
		t.Fatalf("cannot update XMQCluster xmq-up image: %v", err)
	}
	reconcileOnce(t, c, cluster)
	getOrFail(t, c, key, sts)
	if sts.Spec.Replicas == nil || *sts.Spec.Replicas != 2 {
		t.Errorf("StatefulSet xmq-up replicas = %v after same-version image change; want 2", sts.Spec.Replicas)
	}
	if got := findContainer(t, sts.Spec.Template.Spec.Containers, "xmq").Image; got != "registry.example/xmq:custom" {
		t.Errorf("StatefulSet xmq-up image = %s after same-version image change; want registry.example/xmq:custom", got)
	}
}

// TestManagedDependencies checks that spec.redis and spec.postgres make the
// operator deploy single-instance StatefulSets with persistent storage and
// derive the broker URIs from their Services. It also checks that a conflict
// between managed and external URIs, and a missing database key, set Ready=False
// with an explanatory message.
func TestManagedDependencies(t *testing.T) {
	c := newTestClient(t)
	cluster := testCluster("xmq-mgd", "1.2.1", 1)
	cluster.Spec.RedisURI = ""
	cluster.Spec.DatabaseURI = ""
	cluster.Spec.Redis = &xmqv1.ManagedRedis{StorageSize: "2Gi"}
	cluster.Spec.Postgres = &xmqv1.ManagedPostgres{
		StorageSize: "3Gi", User: "xmquser", Database: "xmqdb",
	}
	credentials := &corev1.Secret{
		ObjectMeta: metav1.ObjectMeta{Name: cluster.Spec.CredentialsSecret, Namespace: "default"},
		Data: map[string][]byte{
			"admin":    []byte("admin-pass"),
			"cluster":  []byte("cluster-pass"),
			"database": []byte("db-pass"),
		},
	}
	if err := c.Create(context.Background(), credentials); err != nil {
		t.Fatalf("cannot create credentials Secret: %v", err)
	}
	cluster = createCluster(t, c, cluster)

	reconcileOnce(t, c, cluster)

	redisKey := types.NamespacedName{Name: "xmq-mgd-redis", Namespace: "default"}
	redisSvc := &corev1.Service{}
	getOrFail(t, c, redisKey, redisSvc)
	if len(redisSvc.Spec.Ports) != 1 || redisSvc.Spec.Ports[0].Port != 6379 {
		t.Errorf("Service xmq-mgd-redis ports = %+v; want one port 6379", redisSvc.Spec.Ports)
	}
	redisSts := &appsv1.StatefulSet{}
	getOrFail(t, c, redisKey, redisSts)
	if redisSts.Spec.Replicas == nil || *redisSts.Spec.Replicas != 1 {
		t.Errorf("StatefulSet xmq-mgd-redis replicas = %v; want 1", redisSts.Spec.Replicas)
	}
	redisContainer := findContainer(t, redisSts.Spec.Template.Spec.Containers, "redis")
	if redisContainer.Image != "redis:8-alpine" {
		t.Errorf("StatefulSet xmq-mgd-redis image = %s; want redis:8-alpine", redisContainer.Image)
	}
	if got := redisSts.Spec.VolumeClaimTemplates[0].Spec.Resources.Requests[corev1.ResourceStorage]; got.String() != "2Gi" {
		t.Errorf("StatefulSet xmq-mgd-redis storage = %s; want 2Gi", got.String())
	}

	pgKey := types.NamespacedName{Name: "xmq-mgd-postgres", Namespace: "default"}
	pgSvc := &corev1.Service{}
	getOrFail(t, c, pgKey, pgSvc)
	if len(pgSvc.Spec.Ports) != 1 || pgSvc.Spec.Ports[0].Port != 5432 {
		t.Errorf("Service xmq-mgd-postgres ports = %+v; want one port 5432", pgSvc.Spec.Ports)
	}
	pgSts := &appsv1.StatefulSet{}
	getOrFail(t, c, pgKey, pgSts)
	pgContainer := findContainer(t, pgSts.Spec.Template.Spec.Containers, "postgres")
	if pgContainer.Image != "postgres:16-alpine" {
		t.Errorf("StatefulSet xmq-mgd-postgres image = %s; want postgres:16-alpine", pgContainer.Image)
	}
	if got := pgSts.Spec.VolumeClaimTemplates[0].Spec.Resources.Requests[corev1.ResourceStorage]; got.String() != "3Gi" {
		t.Errorf("StatefulSet xmq-mgd-postgres storage = %s; want 3Gi", got.String())
	}
	env := map[string]corev1.EnvVar{}
	for _, e := range pgContainer.Env {
		env[e.Name] = e
	}
	if env["POSTGRES_USER"].Value != "xmquser" || env["POSTGRES_DB"].Value != "xmqdb" {
		t.Errorf("managed PostgreSQL env user/database = %q/%q; want xmquser/xmqdb",
			env["POSTGRES_USER"].Value, env["POSTGRES_DB"].Value)
	}
	if env["POSTGRES_PASSWORD"].ValueFrom == nil ||
		env["POSTGRES_PASSWORD"].ValueFrom.SecretKeyRef.Name != "xmq-mgd-credentials" ||
		env["POSTGRES_PASSWORD"].ValueFrom.SecretKeyRef.Key != "database" {
		t.Errorf("managed PostgreSQL POSTGRES_PASSWORD source = %+v; want xmq-mgd-credentials/database",
			env["POSTGRES_PASSWORD"].ValueFrom)
	}

	cm := &corev1.ConfigMap{}
	getOrFail(t, c, types.NamespacedName{Name: "xmq-mgd-configs", Namespace: "default"}, cm)
	var config map[string]any
	if err := json.Unmarshal([]byte(cm.Data["xmq-0.conf"]), &config); err != nil {
		t.Fatalf("config xmq-0.conf is not valid JSON: %v", err)
	}
	if got := config["persistence"].(map[string]any)["redis_uri"]; got != "redis://xmq-mgd-redis.default.svc.cluster.local:6379/0" {
		t.Errorf("config persistence.redis_uri = %v; want the managed Redis Service", got)
	}
	wantDB := "postgresql://xmquser:db-pass@xmq-mgd-postgres.default.svc.cluster.local:5432/xmqdb"
	if got := config["authentication"].(map[string]any)["database_uri"]; got != wantDB {
		t.Errorf("config authentication.database_uri = %v; want %s", got, wantDB)
	}
	brokerSts := &appsv1.StatefulSet{}
	getOrFail(t, c, types.NamespacedName{Name: "xmq-mgd", Namespace: "default"}, brokerSts)
	brokerContainer := findContainer(t, brokerSts.Spec.Template.Spec.Containers, "xmq")
	var brokerRedisURI string
	for _, e := range brokerContainer.Env {
		if e.Name == "XMQ_REDIS_URI" {
			brokerRedisURI = e.Value
		}
	}
	if brokerRedisURI != "redis://xmq-mgd-redis.default.svc.cluster.local:6379/0" {
		t.Errorf("broker XMQ_REDIS_URI = %q; want the managed Redis Service", brokerRedisURI)
	}

	// A managed Redis and an explicit redisURI cannot both be set.
	bad := testCluster("xmq-bad-dep", "1.2.1", 1)
	bad.Spec.Redis = &xmqv1.ManagedRedis{}
	bad = createCluster(t, c, bad)
	reconcileOnce(t, c, bad)
	stored := &xmqv1.XMQCluster{}
	getOrFail(t, c, types.NamespacedName{Name: "xmq-bad-dep", Namespace: "default"}, stored)
	if cond := findCondition(stored.Status.Conditions, "Ready"); cond == nil || cond.Status != metav1.ConditionFalse ||
		!contains(cond.Message, "spec.redis") || !contains(cond.Message, "spec.redisURI") {
		t.Errorf("XMQCluster xmq-bad-dep Ready condition = %v; want False naming spec.redis and spec.redisURI", cond)
	}

	// A managed PostgreSQL needs the database key in the credentials Secret.
	nopass := testCluster("xmq-nopass", "1.2.1", 1)
	nopass.Spec.DatabaseURI = ""
	nopass.Spec.Postgres = &xmqv1.ManagedPostgres{}
	emptySecret := &corev1.Secret{
		ObjectMeta: metav1.ObjectMeta{Name: nopass.Spec.CredentialsSecret, Namespace: "default"},
		Data:       map[string][]byte{"admin": []byte("a"), "cluster": []byte("c")},
	}
	if err := c.Create(context.Background(), emptySecret); err != nil {
		t.Fatalf("cannot create credentials Secret for xmq-nopass: %v", err)
	}
	nopass = createCluster(t, c, nopass)
	reconcileOnce(t, c, nopass)
	getOrFail(t, c, types.NamespacedName{Name: "xmq-nopass", Namespace: "default"}, stored)
	if cond := findCondition(stored.Status.Conditions, "Ready"); cond == nil || cond.Status != metav1.ConditionFalse ||
		!contains(cond.Message, "database") || !contains(cond.Message, "xmq-nopass-credentials") {
		t.Errorf("XMQCluster xmq-nopass Ready condition = %v; want False naming the database key and Secret", cond)
	}
}

// assertStatefulSet checks the documented pod policy, probe numbers, preStop, grace
// period, volumeClaimTemplates size and one tls volume per replica.
func assertStatefulSet(t *testing.T, c client.Client, key types.NamespacedName, replicas int32) {
	t.Helper()
	sts := &appsv1.StatefulSet{}
	getOrFail(t, c, key, sts)

	if sts.Spec.PodManagementPolicy != appsv1.OrderedReadyPodManagement {
		t.Errorf("StatefulSet %s podManagementPolicy = %s; want OrderedReady", key.Name, sts.Spec.PodManagementPolicy)
	}
	if sts.Spec.Replicas == nil || *sts.Spec.Replicas != replicas {
		got := int32(-1)
		if sts.Spec.Replicas != nil {
			got = *sts.Spec.Replicas
		}
		t.Errorf("StatefulSet %s replicas = %d; want %d", key.Name, got, replicas)
	}

	template := sts.Spec.Template
	if template.Spec.TerminationGracePeriodSeconds == nil || *template.Spec.TerminationGracePeriodSeconds != 45 {
		got := int64(-1)
		if template.Spec.TerminationGracePeriodSeconds != nil {
			got = *template.Spec.TerminationGracePeriodSeconds
		}
		t.Errorf("StatefulSet %s terminationGracePeriodSeconds = %d; want 45", key.Name, got)
	}

	main := findContainer(t, template.Spec.Containers, "xmq")
	// startup period 2s threshold 60; liveness 10s/3; readiness 5s/2, as documented.
	// The paths matter: liveness must not see the lease through /readyz, or a
	// failover of one node restarts the others.
	assertProbe(t, "startup", main.StartupProbe, 2, 60, "/healthz")
	assertProbe(t, "liveness", main.LivenessProbe, 10, 3, "/healthz")
	assertProbe(t, "readiness", main.ReadinessProbe, 5, 2, "/readyz")

	if main.Lifecycle == nil || main.Lifecycle.PreStop == nil || main.Lifecycle.PreStop.Exec == nil {
		t.Fatalf("StatefulSet %s container xmq has no preStop hook", key.Name)
	}
	command := main.Lifecycle.PreStop.Exec.Command
	if len(command) != 2 || command[0] != "sleep" || command[1] != "10" {
		t.Errorf("StatefulSet %s preStop command = %v; want [sleep 10]", key.Name, command)
	}

	if len(sts.Spec.VolumeClaimTemplates) != 1 {
		t.Fatalf("StatefulSet %s has %d volumeClaimTemplates; want 1", key.Name, len(sts.Spec.VolumeClaimTemplates))
	}
	size := sts.Spec.VolumeClaimTemplates[0].Spec.Resources.Requests[corev1.ResourceStorage]
	if size.Cmp(resource.MustParse("1Gi")) != 0 {
		t.Errorf("StatefulSet %s volumeClaimTemplates config storage = %s; want 1Gi", key.Name, size.String())
	}

	tlsVolumes := 0
	for _, volume := range template.Spec.Volumes {
		if strings.HasPrefix(volume.Name, "tls-") {
			tlsVolumes++
		}
	}
	if tlsVolumes != int(replicas) {
		t.Errorf("StatefulSet %s has %d tls volumes; want %d", key.Name, tlsVolumes, replicas)
	}
}

func assertProbe(t *testing.T, kind string, probe *corev1.Probe, period, threshold int32, path string) {
	t.Helper()
	if probe == nil {
		t.Fatalf("StatefulSet container xmq has no %sProbe", kind)
	}
	if probe.PeriodSeconds != period {
		t.Errorf("%sProbe periodSeconds = %d; want %d", kind, probe.PeriodSeconds, period)
	}
	if probe.TimeoutSeconds != 2 {
		t.Errorf("%sProbe timeoutSeconds = %d; want 2", kind, probe.TimeoutSeconds)
	}
	if probe.FailureThreshold != threshold {
		t.Errorf("%sProbe failureThreshold = %d; want %d", kind, probe.FailureThreshold, threshold)
	}
	if probe.HTTPGet == nil {
		t.Fatalf("%sProbe has no httpGet handler", kind)
	}
	if probe.HTTPGet.Path != path {
		t.Errorf("%sProbe path = %q; want %q", kind, probe.HTTPGet.Path, path)
	}
	if got := probe.HTTPGet.Port.IntValue(); got != 9184 {
		t.Errorf("%sProbe port = %d; want 9184", kind, got)
	}
}

func findContainer(t *testing.T, containers []corev1.Container, name string) corev1.Container {
	t.Helper()
	for _, container := range containers {
		if container.Name == name {
			return container
		}
	}
	t.Fatalf("container %s not found in the pod template", name)
	return corev1.Container{}
}
