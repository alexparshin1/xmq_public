package controllers

import (
	"context"
	"crypto/sha256"
	"database/sql"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"net/url"
	"sort"
	"strconv"
	"strings"
	"time"

	certmanagerv1 "github.com/cert-manager/cert-manager/pkg/apis/certmanager/v1"
	cmmeta "github.com/cert-manager/cert-manager/pkg/apis/meta/v1"
	_ "github.com/lib/pq"
	appsv1 "k8s.io/api/apps/v1"
	batchv1 "k8s.io/api/batch/v1"
	corev1 "k8s.io/api/core/v1"
	policyv1 "k8s.io/api/policy/v1"
	apierrors "k8s.io/apimachinery/pkg/api/errors"
	"k8s.io/apimachinery/pkg/api/meta"
	"k8s.io/apimachinery/pkg/api/resource"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/runtime"
	"k8s.io/apimachinery/pkg/types"
	"k8s.io/apimachinery/pkg/util/intstr"
	ctrl "sigs.k8s.io/controller-runtime"
	"sigs.k8s.io/controller-runtime/pkg/client"
	"sigs.k8s.io/controller-runtime/pkg/controller/controllerutil"
	"sigs.k8s.io/controller-runtime/pkg/handler"
	"sigs.k8s.io/controller-runtime/pkg/log"
	"sigs.k8s.io/controller-runtime/pkg/reconcile"

	xmqv1 "xmq.sptk.net/operator/api/v1"
)

// supportedVersion reports whether the operator generates a configuration the
// broker can read. The generated configuration matches the 1.2 schema, which
// stays backward-compatible across 1.2 patch releases; 1.2.0 predates this
// operator and a new minor line may require fields the operator does not emit.
func supportedVersion(version string) bool {
	parts := strings.Split(version, ".")
	if len(parts) != 3 || parts[0] != "1" || parts[1] != "2" {
		return false
	}
	patch, err := strconv.Atoi(parts[2])
	return err == nil && patch >= 1
}

// versionsCompatible reports whether two XMQ versions may share a cluster
// during a rolling upgrade: the same major version and at most one minor
// version apart. Patch releases inside a minor line always match. This mirrors
// the broker's server/Cluster/VersionCompatibility contract.
func versionsCompatible(first, second string) bool {
	majorA, minorA, okA := versionMajorMinor(first)
	majorB, minorB, okB := versionMajorMinor(second)
	if !okA || !okB || majorA != majorB {
		return false
	}
	diff := minorA - minorB
	if diff < -1 || diff > 1 {
		return false
	}
	return true
}

func versionMajorMinor(version string) (int, int, bool) {
	parts := strings.Split(version, ".")
	if len(parts) < 2 || parts[0] == "" || parts[1] == "" {
		return 0, 0, false
	}
	major, err := strconv.Atoi(parts[0])
	if err != nil || major < 0 {
		return 0, 0, false
	}
	minor, err := strconv.Atoi(parts[1])
	if err != nil || minor < 0 {
		return 0, 0, false
	}
	return major, minor, true
}

// XMQClusterReconciler owns the Kubernetes-side part of an XMQ cluster.
// Redis and PostgreSQL are external and are never created here.
type XMQClusterReconciler struct {
	client.Client
	Scheme *runtime.Scheme
	// Direct reads the XMQCluster itself straight from the API server instead
	// of the manager's informer cache. During development a spec.certManager
	// stored in the API server was observed to come back with empty fields
	// through the cached client while a direct Get returned it intact; the
	// cause was not isolated. The cluster object is small and read once per
	// reconcile, so reading it directly avoids that failure mode. Everything
	// else keeps using the cached client.
	Direct client.Client
}

// +kubebuilder:rbac:groups=xmq.sptk.net,resources=xmqclusters,verbs=get;list;watch;create;update;patch;delete
// +kubebuilder:rbac:groups=xmq.sptk.net,resources=xmqclusters/status,verbs=get;update;patch
// +kubebuilder:rbac:groups=apps,resources=statefulsets,verbs=get;list;watch;create;update;patch;delete
// +kubebuilder:rbac:groups="",resources=configmaps;services;secrets,verbs=get;list;watch;create;update;patch;delete
// +kubebuilder:rbac:groups=batch,resources=jobs,verbs=get;list;watch;create;update;patch;delete
// +kubebuilder:rbac:groups=coordination.k8s.io,resources=leases,verbs=get;list;watch;create;update;patch;delete
// +kubebuilder:rbac:groups="",resources=events,verbs=create;patch
// +kubebuilder:rbac:groups=cert-manager.io,resources=certificates;issuers,verbs=get;list;watch;create;update;patch;delete

func (r *XMQClusterReconciler) Reconcile(ctx context.Context, req ctrl.Request) (ctrl.Result, error) {
	logger := log.FromContext(ctx)

	// Read the cluster through the direct client, not the informer cache; see
	// the Direct field comment on XMQClusterReconciler for why.
	var cluster xmqv1.XMQCluster
	if err := r.Direct.Get(ctx, req.NamespacedName, &cluster); err != nil {
		return ctrl.Result{}, client.IgnoreNotFound(err)
	}

	if !supportedVersion(cluster.Spec.Version) {
		setCondition(&cluster, "Ready", false,
			fmt.Sprintf("XMQ %q is not supported by this operator; supported versions: 1.2.x from 1.2.1 onward", cluster.Spec.Version))
		if err := r.Status().Update(ctx, &cluster); err != nil {
			return ctrl.Result{}, err
		}
		return ctrl.Result{}, nil
	}

	replicas := cluster.Spec.Replicas
	if replicas == 0 {
		replicas = 3
	}

	redisURI, databaseURI, err := r.effectiveURIs(ctx, &cluster)
	if err != nil {
		setCondition(&cluster, "Ready", false, err.Error())
		if statusErr := r.Status().Update(ctx, &cluster); statusErr != nil {
			return ctrl.Result{}, statusErr
		}
		return ctrl.Result{}, nil
	}
	if err := r.ensureManagedDependencies(ctx, &cluster); err != nil {
		return ctrl.Result{}, err
	}

	if err := r.ensureConfigMaps(ctx, &cluster, redisURI, databaseURI); err != nil {
		return ctrl.Result{}, err
	}
	if err := r.ensureCerts(ctx, &cluster); err != nil {
		return ctrl.Result{}, err
	}
	if err := r.ensureServices(ctx, &cluster); err != nil {
		return ctrl.Result{}, err
	}
	if err := r.ensurePodDisruptionBudget(ctx, &cluster, replicas); err != nil {
		return ctrl.Result{}, err
	}
	upgrading, err := r.ensureStatefulSet(ctx, &cluster, replicas, redisURI)
	if err != nil {
		return ctrl.Result{}, err
	}

	var sts appsv1.StatefulSet
	if err := r.Get(ctx, types.NamespacedName{Name: cluster.Name, Namespace: cluster.Namespace}, &sts); err != nil {
		return ctrl.Result{}, err
	}
	cluster.Status.ReadyReplicas = sts.Status.ReadyReplicas
	cluster.Status.ObservedGeneration = cluster.Generation
	setCondition(&cluster, "StatefulSetReady", cluster.Status.ReadyReplicas >= replicas,
		fmt.Sprintf("%d of %d brokers ready", cluster.Status.ReadyReplicas, replicas))

	// A version change outside the one-minor compatibility window stops every
	// pod first and only then applies the new image to the StatefulSet. Inside
	// the window the change is an ordinary ordered rolling update: one pod at a
	// time, each new pod Ready before the next is replaced.
	if upgrading {
		from := appliedVersion(&sts, &cluster)
		if from == "" {
			from = "an unknown version"
		}
		setCondition(&cluster, "UpgradeComplete", false,
			fmt.Sprintf("stopping all XMQ %s brokers before starting %s", from, cluster.Spec.Version))
		setCondition(&cluster, "Ready", false, "cluster upgrade in progress")
		if err := r.Status().Update(ctx, &cluster); err != nil {
			return ctrl.Result{}, err
		}
		return ctrl.Result{RequeueAfter: 5 * time.Second}, nil
	}
	upgradeComplete := sts.Annotations[versionAnnotation] == cluster.Spec.Version &&
		sts.Status.ObservedGeneration >= sts.Generation &&
		sts.Status.UpdatedReplicas >= replicas
	if upgradeComplete {
		setCondition(&cluster, "UpgradeComplete", true,
			fmt.Sprintf("all brokers run XMQ %s", cluster.Spec.Version))
	} else {
		setCondition(&cluster, "UpgradeComplete", false,
			fmt.Sprintf("waiting for all brokers to run XMQ %s", cluster.Spec.Version))
	}

	// Initial Setup needs a running broker, so wait for at least one pod before starting the Job.
	if cluster.Status.ReadyReplicas == 0 {
		setCondition(&cluster, "Ready", false,
			fmt.Sprintf("%d of %d brokers ready", cluster.Status.ReadyReplicas, replicas))
		if err := r.Status().Update(ctx, &cluster); err != nil {
			return ctrl.Result{}, err
		}
		return ctrl.Result{RequeueAfter: 10 * time.Second}, nil
	}

	if err := r.ensureSetupJob(ctx, &cluster); err != nil {
		return ctrl.Result{}, err
	}

	var job batchv1.Job
	if err := r.Get(ctx, types.NamespacedName{Name: cluster.Name + "-setup", Namespace: cluster.Namespace}, &job); err != nil {
		return ctrl.Result{}, err
	}
	setupDone := false
	for _, condition := range job.Status.Conditions {
		if condition.Type == batchv1.JobComplete && condition.Status == corev1.ConditionTrue {
			setupDone = true
		}
	}
	setCondition(&cluster, "SetupComplete", setupDone, "initial accounts password setup")

	if setupDone {
		if err := r.syncClusterCredential(ctx, &cluster, databaseURI); err != nil {
			logger.Error(err, "cannot sync the cluster credential")
			setCondition(&cluster, "ClusterCredentialReady", false, err.Error())
		} else {
			setCondition(&cluster, "ClusterCredentialReady", true, "outgoing cluster links use the configured password")
		}
	}

	ready := cluster.Status.ReadyReplicas >= replicas && upgradeComplete && setupDone &&
		meta.IsStatusConditionTrue(cluster.Status.Conditions, "ClusterCredentialReady")
	setCondition(&cluster, "Ready", ready, "cluster is serving clients with working cluster links")
	if err := r.Status().Update(ctx, &cluster); err != nil {
		return ctrl.Result{}, err
	}
	return ctrl.Result{RequeueAfter: 30 * time.Second}, nil
}

func setCondition(cluster *xmqv1.XMQCluster, kind string, ok bool, message string) {
	status := metav1.ConditionFalse
	reason := "NotReady"
	if ok {
		status = metav1.ConditionTrue
		reason = "Ready"
	}
	meta.SetStatusCondition(&cluster.Status.Conditions, metav1.Condition{
		Type: kind, Status: status, Reason: reason, Message: message,
		ObservedGeneration: cluster.Generation,
	})
}

func managedPostgresUser(cluster *xmqv1.XMQCluster) string {
	if cluster.Spec.Postgres != nil && cluster.Spec.Postgres.User != "" {
		return cluster.Spec.Postgres.User
	}
	return "xmq"
}

func managedPostgresDatabase(cluster *xmqv1.XMQCluster) string {
	if cluster.Spec.Postgres != nil && cluster.Spec.Postgres.Database != "" {
		return cluster.Spec.Postgres.Database
	}
	return "xmq"
}

func managedRedisImage(opts *xmqv1.ManagedRedis) string {
	if opts != nil && opts.Image != "" {
		return opts.Image
	}
	return "redis:8-alpine"
}

func managedPostgresImage(opts *xmqv1.ManagedPostgres) string {
	if opts != nil && opts.Image != "" {
		return opts.Image
	}
	return "postgres:16-alpine"
}

func managedStorageSize(value, field string) (resource.Quantity, error) {
	if value == "" {
		value = "1Gi"
	}
	size, err := resource.ParseQuantity(value)
	if err != nil {
		return resource.Quantity{}, fmt.Errorf("%s: %q is not a storage quantity: %v", field, value, err)
	}
	return size, nil
}

// effectiveURIs resolves the Redis and PostgreSQL URIs the brokers use. With
// spec.redis/spec.postgres set, the operator points at the Services it creates
// and builds the PostgreSQL URI from the "database" key of CredentialsSecret.
func (r *XMQClusterReconciler) effectiveURIs(ctx context.Context, cluster *xmqv1.XMQCluster) (string, string, error) {
	redisURI := cluster.Spec.RedisURI
	if cluster.Spec.Redis != nil {
		if redisURI != "" {
			return "", "", fmt.Errorf("spec.redis is set, so spec.redisURI must be empty; remove %q", redisURI)
		}
		redisURI = fmt.Sprintf("redis://%s-redis.%s.svc.cluster.local:6379/0", cluster.Name, cluster.Namespace)
	} else if redisURI == "" {
		return "", "", fmt.Errorf("spec.redisURI is required when spec.redis is not set")
	}

	databaseURI := cluster.Spec.DatabaseURI
	if cluster.Spec.Postgres != nil {
		if databaseURI != "" {
			return "", "", fmt.Errorf("spec.postgres is set, so spec.databaseURI must be empty")
		}
		var secret corev1.Secret
		key := types.NamespacedName{Name: cluster.Spec.CredentialsSecret, Namespace: cluster.Namespace}
		if err := r.Get(ctx, key, &secret); err != nil {
			return "", "", fmt.Errorf("cannot read credentials Secret %s for managed PostgreSQL: %w", key.Name, err)
		}
		password := string(secret.Data["database"])
		if password == "" {
			return "", "", fmt.Errorf("credentials Secret %s has no \"database\" key for managed PostgreSQL", key.Name)
		}
		u := url.URL{
			Scheme: "postgresql",
			User:   url.UserPassword(managedPostgresUser(cluster), password),
			Host:   fmt.Sprintf("%s-postgres.%s.svc.cluster.local:5432", cluster.Name, cluster.Namespace),
			Path:   "/" + managedPostgresDatabase(cluster),
		}
		databaseURI = u.String()
	} else if databaseURI == "" {
		return "", "", fmt.Errorf("spec.databaseURI is required when spec.postgres is not set")
	}
	return redisURI, databaseURI, nil
}

func (r *XMQClusterReconciler) ensureManagedDependencies(ctx context.Context, cluster *xmqv1.XMQCluster) error {
	if cluster.Spec.Redis == nil {
		if err := r.deleteManaged(ctx, cluster.Namespace, cluster.Name+"-redis"); err != nil {
			return err
		}
	} else if err := r.ensureManagedRedis(ctx, cluster); err != nil {
		return err
	}
	if cluster.Spec.Postgres == nil {
		if err := r.deleteManaged(ctx, cluster.Namespace, cluster.Name+"-postgres"); err != nil {
			return err
		}
	} else {
		if err := r.ensureManagedPostgres(ctx, cluster); err != nil {
			return err
		}
	}
	return nil
}

// deleteManaged removes the operator-created StatefulSet and Service when a
// managed dependency is switched off. The PersistentVolumeClaim is left in
// place so the data is not lost by a configuration change.
func (r *XMQClusterReconciler) deleteManaged(ctx context.Context, namespace, name string) error {
	for _, obj := range []client.Object{
		&appsv1.StatefulSet{ObjectMeta: metav1.ObjectMeta{Name: name, Namespace: namespace}},
		&corev1.Service{ObjectMeta: metav1.ObjectMeta{Name: name, Namespace: namespace}},
	} {
		if err := r.Get(ctx, types.NamespacedName{Name: name, Namespace: namespace}, obj); err != nil {
			if apierrors.IsNotFound(err) {
				continue
			}
			return err
		}
		if err := r.Delete(ctx, obj); err != nil && !apierrors.IsNotFound(err) {
			return err
		}
	}
	return nil
}

func (r *XMQClusterReconciler) ensureManagedRedis(ctx context.Context, cluster *xmqv1.XMQCluster) error {
	opts := cluster.Spec.Redis
	if opts == nil {
		return nil
	}
	name := cluster.Name + "-redis"
	storage, err := managedStorageSize(opts.StorageSize, "spec.redis.storageSize")
	if err != nil {
		return err
	}
	labels := map[string]string{"app": name}

	svc := &corev1.Service{ObjectMeta: metav1.ObjectMeta{Name: name, Namespace: cluster.Namespace}}
	_, err = controllerutil.CreateOrUpdate(ctx, r.Client, svc, func() error {
		svc.Spec.Selector = labels
		svc.Spec.Ports = []corev1.ServicePort{{Name: "redis", Port: 6379, TargetPort: intstr.FromInt32(6379)}}
		return ctrl.SetControllerReference(cluster, svc, r.Scheme)
	})
	if err != nil {
		return err
	}

	sts := &appsv1.StatefulSet{ObjectMeta: metav1.ObjectMeta{Name: name, Namespace: cluster.Namespace}}
	_, err = controllerutil.CreateOrUpdate(ctx, r.Client, sts, func() error {
		sts.Spec.ServiceName = name
		sts.Spec.Replicas = ptr(int32(1))
		sts.Spec.Selector = &metav1.LabelSelector{MatchLabels: labels}
		sts.Spec.Template = corev1.PodTemplateSpec{
			ObjectMeta: metav1.ObjectMeta{Labels: labels},
			Spec: corev1.PodSpec{
				Containers: []corev1.Container{{
					Name: "redis", Image: managedRedisImage(opts), ImagePullPolicy: corev1.PullIfNotPresent,
					Args:  []string{"redis-server", "--appendonly", "yes"},
					Ports: []corev1.ContainerPort{{Name: "redis", ContainerPort: 6379}},
					ReadinessProbe: &corev1.Probe{
						ProbeHandler:  corev1.ProbeHandler{Exec: &corev1.ExecAction{Command: []string{"redis-cli", "ping"}}},
						PeriodSeconds: 5, TimeoutSeconds: 2, FailureThreshold: 2},
					LivenessProbe: &corev1.Probe{
						ProbeHandler:  corev1.ProbeHandler{Exec: &corev1.ExecAction{Command: []string{"redis-cli", "ping"}}},
						PeriodSeconds: 10, TimeoutSeconds: 2, FailureThreshold: 3},
					VolumeMounts: []corev1.VolumeMount{{Name: "data", MountPath: "/data"}},
				}},
			},
		}
		sts.Spec.VolumeClaimTemplates = []corev1.PersistentVolumeClaim{{
			ObjectMeta: metav1.ObjectMeta{Name: "data"},
			Spec: corev1.PersistentVolumeClaimSpec{
				AccessModes: []corev1.PersistentVolumeAccessMode{corev1.ReadWriteOnce},
				Resources: corev1.VolumeResourceRequirements{
					Requests: corev1.ResourceList{corev1.ResourceStorage: storage},
				},
			},
		}}
		return ctrl.SetControllerReference(cluster, sts, r.Scheme)
	})
	return err
}

func (r *XMQClusterReconciler) ensureManagedPostgres(ctx context.Context, cluster *xmqv1.XMQCluster) error {
	opts := cluster.Spec.Postgres
	if opts == nil {
		return nil
	}
	name := cluster.Name + "-postgres"
	storage, err := managedStorageSize(opts.StorageSize, "spec.postgres.storageSize")
	if err != nil {
		return err
	}
	user := managedPostgresUser(cluster)
	database := managedPostgresDatabase(cluster)
	labels := map[string]string{"app": name}

	svc := &corev1.Service{ObjectMeta: metav1.ObjectMeta{Name: name, Namespace: cluster.Namespace}}
	_, err = controllerutil.CreateOrUpdate(ctx, r.Client, svc, func() error {
		svc.Spec.Selector = labels
		svc.Spec.Ports = []corev1.ServicePort{{Name: "postgres", Port: 5432, TargetPort: intstr.FromInt32(5432)}}
		return ctrl.SetControllerReference(cluster, svc, r.Scheme)
	})
	if err != nil {
		return err
	}

	sts := &appsv1.StatefulSet{ObjectMeta: metav1.ObjectMeta{Name: name, Namespace: cluster.Namespace}}
	_, err = controllerutil.CreateOrUpdate(ctx, r.Client, sts, func() error {
		sts.Spec.ServiceName = name
		sts.Spec.Replicas = ptr(int32(1))
		sts.Spec.Selector = &metav1.LabelSelector{MatchLabels: labels}
		sts.Spec.Template = corev1.PodTemplateSpec{
			ObjectMeta: metav1.ObjectMeta{Labels: labels},
			Spec: corev1.PodSpec{
				Containers: []corev1.Container{{
					Name: "postgres", Image: managedPostgresImage(opts), ImagePullPolicy: corev1.PullIfNotPresent,
					Ports: []corev1.ContainerPort{{Name: "postgres", ContainerPort: 5432}},
					Env: []corev1.EnvVar{
						{Name: "POSTGRES_USER", Value: user},
						{Name: "POSTGRES_DB", Value: database},
						{Name: "POSTGRES_PASSWORD", ValueFrom: secretKey(cluster.Spec.CredentialsSecret, "database")},
						{Name: "PGDATA", Value: "/var/lib/postgresql/data/pgdata"},
					},
					ReadinessProbe: &corev1.Probe{
						ProbeHandler: corev1.ProbeHandler{Exec: &corev1.ExecAction{
							Command: []string{"pg_isready", "-U", user, "-d", database}}},
						PeriodSeconds: 5, TimeoutSeconds: 2, FailureThreshold: 2},
					LivenessProbe: &corev1.Probe{
						ProbeHandler: corev1.ProbeHandler{Exec: &corev1.ExecAction{
							Command: []string{"pg_isready", "-U", user, "-d", database}}},
						PeriodSeconds: 10, TimeoutSeconds: 2, FailureThreshold: 3},
					VolumeMounts: []corev1.VolumeMount{{Name: "data", MountPath: "/var/lib/postgresql/data"}},
				}},
			},
		}
		sts.Spec.VolumeClaimTemplates = []corev1.PersistentVolumeClaim{{
			ObjectMeta: metav1.ObjectMeta{Name: "data"},
			Spec: corev1.PersistentVolumeClaimSpec{
				AccessModes: []corev1.PersistentVolumeAccessMode{corev1.ReadWriteOnce},
				Resources: corev1.VolumeResourceRequirements{
					Requests: corev1.ResourceList{corev1.ResourceStorage: storage},
				},
			},
		}}
		return ctrl.SetControllerReference(cluster, sts, r.Scheme)
	})
	return err
}

func (r *XMQClusterReconciler) ensureConfigMaps(ctx context.Context, cluster *xmqv1.XMQCluster, redisURI, databaseURI string) error {
	configs := map[string]string{}
	replicas := cluster.Spec.Replicas
	if replicas == 0 {
		replicas = 3
	}
	for i := int32(0); i < replicas; i++ {
		config, err := brokerConfig(cluster, i, redisURI, databaseURI)
		if err != nil {
			return err
		}
		configs[fmt.Sprintf("xmq-%d.conf", i)] = config
	}

	cm := &corev1.ConfigMap{ObjectMeta: metav1.ObjectMeta{Name: cluster.Name + "-configs", Namespace: cluster.Namespace}}
	_, err := controllerutil.CreateOrUpdate(ctx, r.Client, cm, func() error {
		cm.Data = configs
		return ctrl.SetControllerReference(cluster, cm, r.Scheme)
	})
	if err != nil {
		return err
	}

	ext := &corev1.ConfigMap{ObjectMeta: metav1.ObjectMeta{Name: cluster.Name + "-extensions", Namespace: cluster.Namespace}}
	_, err = controllerutil.CreateOrUpdate(ctx, r.Client, ext, func() error {
		ext.Data = map[string]string{"50-user-database.conf": userDatabaseExtension()}
		return ctrl.SetControllerReference(cluster, ext, r.Scheme)
	})
	return err
}

func brokerConfig(cluster *xmqv1.XMQCluster, i int32, redisURI, databaseURI string) (string, error) {
	persistence := true
	if cluster.Spec.EnablePersistence != nil {
		persistence = *cluster.Spec.EnablePersistence
	}
	config := map[string]any{
		"connections": map[string]any{
			"listener": []any{
				map[string]any{"id": 1, "name": "MQTT", "bind_ip": "0.0.0.0", "port": 1883, "threads": 4, "protocol": "MQTT", "enable": true},
				map[string]any{"id": 2, "name": "MQTT+SSL", "bind_ip": "0.0.0.0", "port": 8883, "threads": 4, "protocol": "MQTT+SSL", "enable": true},
			},
			"ssl_keys": map[string]any{
				"cafile": "/etc/xmq/certs/ca.crt", "keyfile": "/etc/xmq/certs/node.key",
				"certfile": "/etc/xmq/certs/node.crt", "verify_depth": "3",
			},
		},
		"queue_limits":   map[string]any{"max_size": 0, "max_inflight_messages": 0, "max_bytes": 0},
		"server_limits":  map[string]any{"send_threads": "auto", "receive_threads": "auto", "delivery_threads": "auto", "max_topic_alias": 128},
		"authentication": map[string]any{"allow_anonymous": true, "database_uri": databaseURI},
		"persistence": map[string]any{
			"redis_uri": redisURI, "clean_start": false,
			"enabled": persistence, "max_redis_connections": 4, "max_queued_writes": 0,
		},
		"logging": map[string]any{
			"log_to": "xmq_server.log", "format": "json", "keep_logs": 7, "min_log_level": "INFO",
			"log_level": map[string]string{
				"connect": "INFO", "disconnect": "INFO", "subscribe": "INFO", "unsubscribe": "INFO",
				"publish": "INFO", "ack": "INFO", "server_connections": "INFO", "server_events": "INFO",
				"cluster_connections": "INFO", "cluster_events": "INFO",
			},
		},
		"web_service": map[string]any{
			"listener_port": 18883, "encrypted": true,
			"certfile": "/etc/xmq/certs/node.crt", "keyfile": "/etc/xmq/certs/node.key",
		},
		"prometheus": map[string]any{"enabled": true, "bind_ip": "0.0.0.0", "port": 9184},
		"bridges":    []any{},
		"cluster": map[string]any{
			"this_node": map[string]any{
				"node_name": fmt.Sprintf("%s-%d", cluster.Name, i),
				"host_port": fmt.Sprintf("%s-%d.%s.%s.svc.cluster.local:8883", cluster.Name, i, cluster.Name, cluster.Namespace),
				"encrypted": true,
			},
			"nodes": []any{}, "enabled": true, "lease_seconds": 10,
		},
	}
	data, err := json.MarshalIndent(config, "", "  ")
	if err != nil {
		return "", err
	}
	return string(data) + "\n", nil
}

func userDatabaseExtension() string {
	return `{
  "extensions": [
    {
      "name": "user-database",
      "library": "/usr/local/lib/xmq-extensions/libxmq_user_database.so",
      "enabled": true,
      "required": true,
      "settings": {"username": "", "password": "", "unknown_user": "deny"}
    }
  ]
}
`
}

// certManagerIssuerGroup is the API group every cert-manager.io object lives in.
const certManagerIssuerGroup = "cert-manager.io"

// ensureCerts creates the cert-manager objects for spec.certManager. A CA
// Certificate (<name>-ca, isCA: true) is issued through the configured issuer
// and its key pair lands in cluster.Spec.CASecret; the operator then creates a
// namespace Issuer (<name>-ca) backed by that CA Secret, because the pod
// Certificates must be signed by this CA to chain to the CA certificate the
// pods trust. One Certificate per broker pod uses the DNS names the broker
// actually presents: the StatefulSet pod DNS plus the headless service names.
//
// The configured issuer only signs the CA Certificate. A selfSigned issuer
// bootstraps the whole chain; with a cert-manager "ca" issuer its own CA
// Secret must exist beforehand (the issuer never creates it).
func (r *XMQClusterReconciler) ensureCerts(ctx context.Context, cluster *xmqv1.XMQCluster) error {
	opts := cluster.Spec.CertManager
	if opts == nil {
		return nil
	}
	group := certManagerIssuerGroup
	if opts.IssuerGroup != "" {
		group = opts.IssuerGroup
	}

	ca := &certmanagerv1.Certificate{
		ObjectMeta: metav1.ObjectMeta{Name: cluster.Name + "-ca", Namespace: cluster.Namespace},
	}
	_, err := controllerutil.CreateOrUpdate(ctx, r.Client, ca, func() error {
		ca.Spec = certmanagerv1.CertificateSpec{
			CommonName:  cluster.Name + "-ca",
			IsCA:        true,
			SecretName:  cluster.Spec.CASecret,
			PrivateKey:  &certmanagerv1.CertificatePrivateKey{Algorithm: certmanagerv1.RSAKeyAlgorithm, Size: 2048},
			IssuerRef:   cmmeta.IssuerReference{Name: opts.IssuerName, Kind: opts.IssuerKind, Group: group},
			Duration:    &metav1.Duration{Duration: 10 * 365 * 24 * time.Hour},
			RenewBefore: &metav1.Duration{Duration: 30 * 24 * time.Hour},
			Usages: []certmanagerv1.KeyUsage{
				certmanagerv1.UsageCertSign, certmanagerv1.UsageCRLSign,
			},
		}
		return ctrl.SetControllerReference(cluster, ca, r.Scheme)
	})
	if err != nil {
		return err
	}

	// The CA Certificate's own issuer signs the CA Certificate; the pod
	// Certificates need an issuer whose CA is that new Certificate, or they
	// would be signed by the configured issuer directly and fail to chain to
	// the CA certificate the pods mount.
	caIssuer := &certmanagerv1.Issuer{
		ObjectMeta: metav1.ObjectMeta{Name: cluster.Name + "-ca", Namespace: cluster.Namespace},
	}
	_, err = controllerutil.CreateOrUpdate(ctx, r.Client, caIssuer, func() error {
		caIssuer.Spec = certmanagerv1.IssuerSpec{IssuerConfig: certmanagerv1.IssuerConfig{
			CA: &certmanagerv1.CAIssuer{SecretName: cluster.Spec.CASecret},
		}}
		return ctrl.SetControllerReference(cluster, caIssuer, r.Scheme)
	})
	if err != nil {
		return err
	}

	replicas := cluster.Spec.Replicas
	if replicas == 0 {
		replicas = 3
	}
	for i := int32(0); i < replicas; i++ {
		cert := &certmanagerv1.Certificate{
			ObjectMeta: metav1.ObjectMeta{Name: fmt.Sprintf("%s-tls-%d", cluster.Name, i), Namespace: cluster.Namespace},
		}
		_, err := controllerutil.CreateOrUpdate(ctx, r.Client, cert, func() error {
			cert.Spec = certmanagerv1.CertificateSpec{
				CommonName: fmt.Sprintf("%s-%d", cluster.Name, i),
				// The Secret name is the one the pod mounts: <tlsSecretPrefix>-<i>.
				SecretName: fmt.Sprintf("%s-%d", cluster.Spec.TLSSecretPrefix, i),
				DNSNames: []string{
					fmt.Sprintf("%s-%d.%s.%s.svc.cluster.local", cluster.Name, i, cluster.Name, cluster.Namespace),
					fmt.Sprintf("%s-%d.%s.%s.svc", cluster.Name, i, cluster.Name, cluster.Namespace),
				},
				PrivateKey:  &certmanagerv1.CertificatePrivateKey{Algorithm: certmanagerv1.RSAKeyAlgorithm, Size: 2048},
				IssuerRef:   cmmeta.IssuerReference{Name: cluster.Name + "-ca", Kind: "Issuer", Group: certManagerIssuerGroup},
				Duration:    &metav1.Duration{Duration: 90 * 24 * time.Hour},
				RenewBefore: &metav1.Duration{Duration: 60 * 24 * time.Hour},
				Usages: []certmanagerv1.KeyUsage{
					certmanagerv1.UsageServerAuth, certmanagerv1.UsageClientAuth,
				},
			}
			return ctrl.SetControllerReference(cluster, cert, r.Scheme)
		})
		if err != nil {
			return err
		}
	}
	return nil
}

func (r *XMQClusterReconciler) ensureServices(ctx context.Context, cluster *xmqv1.XMQCluster) error {
	selector := map[string]string{"app": cluster.Name}
	for _, svc := range []*corev1.Service{
		{
			ObjectMeta: metav1.ObjectMeta{Name: cluster.Name, Namespace: cluster.Namespace},
			Spec: corev1.ServiceSpec{
				ClusterIP: corev1.ClusterIPNone, Selector: selector,
				// Cluster links resolve xmq-N by DNS before readiness succeeds; the NodePort
				// service must keep publishing only ready pods to clients.
				PublishNotReadyAddresses: true,
				Ports:                    servicePorts(),
			},
		},
		{
			ObjectMeta: metav1.ObjectMeta{Name: cluster.Name + "-nodeport", Namespace: cluster.Namespace},
			Spec: corev1.ServiceSpec{
				Type: corev1.ServiceTypeNodePort, Selector: selector,
				Ports: servicePorts(),
			},
		},
	} {
		_, err := controllerutil.CreateOrUpdate(ctx, r.Client, svc, func() error {
			svc.Spec.Selector = selector
			svc.Spec.Ports = servicePorts()
			if svc.Spec.ClusterIP == corev1.ClusterIPNone {
				svc.Spec.PublishNotReadyAddresses = true
			}
			return ctrl.SetControllerReference(cluster, svc, r.Scheme)
		})
		if err != nil {
			return err
		}
	}
	return nil
}

// A node drain may take one broker down but never all of them: with a single lease, losing the
// whole StatefulSet at once is an outage rather than a degradation. With one replica the only
// budget that permits a drain at all is maxUnavailable=1.
func (r *XMQClusterReconciler) ensurePodDisruptionBudget(ctx context.Context, cluster *xmqv1.XMQCluster, replicas int32) error {
	pdb := &policyv1.PodDisruptionBudget{
		ObjectMeta: metav1.ObjectMeta{Name: cluster.Name, Namespace: cluster.Namespace},
	}
	_, err := controllerutil.CreateOrUpdate(ctx, r.Client, pdb, func() error {
		pdb.Spec.Selector = &metav1.LabelSelector{MatchLabels: map[string]string{"app": cluster.Name}}
		// Clear both before choosing one, or a cluster scaled down to one replica keeps a
		// stale minAvailable that blocks every voluntary disruption forever.
		pdb.Spec.MinAvailable = nil
		pdb.Spec.MaxUnavailable = nil
		if replicas > 1 {
			minAvailable := intstr.FromInt32(replicas - 1)
			pdb.Spec.MinAvailable = &minAvailable
		} else {
			maxUnavailable := intstr.FromInt32(1)
			pdb.Spec.MaxUnavailable = &maxUnavailable
		}
		return ctrl.SetControllerReference(cluster, pdb, r.Scheme)
	})
	return err
}

func servicePorts() []corev1.ServicePort {
	return []corev1.ServicePort{
		{Name: "mqtt", Port: 1883},
		{Name: "mqtts", Port: 8883},
		{Name: "metrics", Port: 9184},
		{Name: "web", Port: 18883},
	}
}

const (
	// certHashAnnotation carries a hash of the certificate Secrets the pods
	// mount. Changing it changes the StatefulSet pod template, so Kubernetes
	// rolls the pods in order and each init container copies the new key pairs
	// into its PVC.
	certHashAnnotation = "xmq.sptk.net/certificate-hash"
	// versionAnnotation records the XMQ version the StatefulSet pod template
	// currently runs, on the StatefulSet metadata so updating it does not roll
	// pods by itself. A change of spec.version is staged as a full stop first.
	versionAnnotation = "xmq.sptk.net/version"
)

// certificateSecretsHash hashes the CA Secret and every per-pod certificate
// Secret. A missing Secret hashes distinctly from an existing one, so the
// annotation changes when cert-manager creates the Secret or renews its contents.
func (r *XMQClusterReconciler) certificateSecretsHash(ctx context.Context, cluster *xmqv1.XMQCluster, replicas int32) (string, error) {
	h := sha256.New()
	hashSecret := func(name string) error {
		h.Write([]byte(name + "\n"))
		var secret corev1.Secret
		err := r.Get(ctx, types.NamespacedName{Name: name, Namespace: cluster.Namespace}, &secret)
		if apierrors.IsNotFound(err) {
			h.Write([]byte("missing\n"))
			return nil
		}
		if err != nil {
			return err
		}
		keys := make([]string, 0, len(secret.Data))
		for key := range secret.Data {
			keys = append(keys, key)
		}
		sort.Strings(keys)
		for _, key := range keys {
			h.Write([]byte(key + "="))
			h.Write(secret.Data[key])
			h.Write([]byte("\n"))
		}
		return nil
	}

	if err := hashSecret(cluster.Spec.CASecret); err != nil {
		return "", err
	}
	for i := int32(0); i < replicas; i++ {
		if err := hashSecret(fmt.Sprintf("%s-%d", cluster.Spec.TLSSecretPrefix, i)); err != nil {
			return "", err
		}
	}
	return hex.EncodeToString(h.Sum(nil)), nil
}

func desiredImage(cluster *xmqv1.XMQCluster) string {
	if cluster.Spec.Image != "" {
		return cluster.Spec.Image
	}
	return "alexeyparshin/xmq:" + cluster.Spec.Version
}

func statefulSetImage(sts *appsv1.StatefulSet) string {
	for _, container := range sts.Spec.Template.Spec.Containers {
		if container.Name == "xmq" {
			return container.Image
		}
	}
	return ""
}

// appliedVersion is the version the StatefulSet template runs. The annotation on
// the StatefulSet metadata is authoritative; a StatefulSet created before that
// annotation existed falls back to the default image tag, and an unknown custom
// image that differs from the desired image is treated as another version so
// the upgrade takes the safe full-stop path.
func appliedVersion(sts *appsv1.StatefulSet, cluster *xmqv1.XMQCluster) string {
	if version := sts.Annotations[versionAnnotation]; version != "" {
		return version
	}
	image := statefulSetImage(sts)
	if tag, ok := strings.CutPrefix(image, "alexeyparshin/xmq:"); ok {
		return tag
	}
	if image == desiredImage(cluster) {
		return cluster.Spec.Version
	}
	return ""
}

// ensureStatefulSet reconciles the StatefulSet. A version change inside the
// one-minor compatibility window updates the template in place; Kubernetes
// rolls the pods in order (highest ordinal first) and waits for each replacement
// to become Ready before the next. A jump outside the window cannot form a
// mixed-version cluster, so it keeps the safe path: scale the old version to
// zero, wait until its pods are gone, then apply the new image.
// It returns upgrading=true while such a full-stop upgrade is waiting for the
// old pods to disappear.
func (r *XMQClusterReconciler) ensureStatefulSet(ctx context.Context, cluster *xmqv1.XMQCluster, replicas int32, redisURI string) (bool, error) {
	image := desiredImage(cluster)
	certHash, err := r.certificateSecretsHash(ctx, cluster, replicas)
	if err != nil {
		return false, err
	}

	key := types.NamespacedName{Name: cluster.Name, Namespace: cluster.Namespace}
	var current appsv1.StatefulSet
	if err := r.Get(ctx, key, &current); err == nil {
		currentVersion := appliedVersion(&current, cluster)
		versionChange := currentVersion != cluster.Spec.Version
		if currentVersion == "" {
			versionChange = statefulSetImage(&current) != image
		}
		if versionChange && !versionsCompatible(currentVersion, cluster.Spec.Version) {
			if current.Spec.Replicas == nil || *current.Spec.Replicas != 0 {
				zero := int32(0)
				current.Spec.Replicas = &zero
				if err := r.Update(ctx, &current); err != nil {
					return false, err
				}
				return true, nil
			}
			// Wait until the StatefulSet controller has observed replicas=0 and
			// all old pods are gone, or the new version would meet them.
			if current.Status.Replicas != 0 || current.Status.ObservedGeneration < current.Generation {
				return true, nil
			}
		}
	} else if !apierrors.IsNotFound(err) {
		return false, err
	}

	sts := &appsv1.StatefulSet{ObjectMeta: metav1.ObjectMeta{Name: cluster.Name, Namespace: cluster.Namespace}}
	_, err = controllerutil.CreateOrUpdate(ctx, r.Client, sts, func() error {
		if sts.Annotations == nil {
			sts.Annotations = map[string]string{}
		}
		sts.Annotations[versionAnnotation] = cluster.Spec.Version
		sts.Spec.ServiceName = cluster.Name
		sts.Spec.Replicas = &replicas
		// Ordered start avoids several nodes creating the SQL schema at once.
		sts.Spec.PodManagementPolicy = appsv1.OrderedReadyPodManagement
		// Ordered rolling replacement: one ordinal at a time, each replacement
		// Ready before the next pod is removed. A compatible version change and a
		// rollback inside the compatibility window both take this path.
		sts.Spec.UpdateStrategy = appsv1.StatefulSetUpdateStrategy{Type: appsv1.RollingUpdateStatefulSetStrategyType}
		sts.Spec.Selector = &metav1.LabelSelector{MatchLabels: map[string]string{"app": cluster.Name}}
		pod := corev1.PodTemplateSpec{
			ObjectMeta: metav1.ObjectMeta{
				Labels:      map[string]string{"app": cluster.Name},
				Annotations: map[string]string{certHashAnnotation: certHash},
			},
		}
		// cert-manager writes tls.crt/tls.key into the Secrets; the pod waits for
		// them before copying. Without cert-manager the Secrets come from
		// gen-certs.sh with node.crt/node.key, so one script covers both.
		certsReady := `
set -eu
if [ -n "${XMQ_CERT_MANAGER:-}" ]; then
  echo "waiting for cert-manager to write the CA and node certificates"
  until [ -f /ca/tls.crt ] && [ -f /tls/$ordinal/tls.key ]; do sleep 2; done
  mkdir -p /etc/xmq/certs
  cp /ca/tls.crt /etc/xmq/certs/ca.crt
  cp /tls/$ordinal/tls.crt /etc/xmq/certs/node.crt
  cp /tls/$ordinal/tls.key /etc/xmq/certs/node.key
else
  mkdir -p /etc/xmq/certs
  cp /ca/ca.crt /etc/xmq/certs/ca.crt
  cp /tls/$ordinal/node.crt /etc/xmq/certs/node.crt
  cp /tls/$ordinal/node.key /etc/xmq/certs/node.key
fi
`
		init := corev1.Container{
			Name: "init", Image: "alpine:3.20",
			Command: []string{"/bin/sh", "-c"},
			Args: []string{`
set -eu
ordinal=${POD_NAME##*-}
cp /config/$POD_NAME.conf /etc/xmq/xmq_server.conf
if [ ! -f /etc/xmq/xmq_node.id ]; then cat /proc/sys/kernel/random/uuid > /etc/xmq/xmq_node.id; fi
` + certsReady},
			Env: []corev1.EnvVar{{Name: "POD_NAME", ValueFrom: &corev1.EnvVarSource{
				FieldRef: &corev1.ObjectFieldSelector{FieldPath: "metadata.name"}}}},
		}
		if cluster.Spec.CertManager != nil {
			init.Env = append(init.Env, corev1.EnvVar{Name: "XMQ_CERT_MANAGER", Value: "true"})
		}
		init.VolumeMounts = append(init.VolumeMounts, corev1.VolumeMount{Name: "config", MountPath: "/etc/xmq"})
		init.VolumeMounts = append(init.VolumeMounts, corev1.VolumeMount{Name: "configs", MountPath: "/config"})
		init.VolumeMounts = append(init.VolumeMounts, corev1.VolumeMount{Name: "ca", MountPath: "/ca"})
		for i := int32(0); i < replicas; i++ {
			init.VolumeMounts = append(init.VolumeMounts, corev1.VolumeMount{
				Name: fmt.Sprintf("tls-%d", i), MountPath: fmt.Sprintf("/tls/%d", i),
			})
		}

		main := corev1.Container{
			Name: "xmq", Image: image, ImagePullPolicy: corev1.PullIfNotPresent,
			Ports: []corev1.ContainerPort{
				{Name: "mqtt", ContainerPort: 1883}, {Name: "mqtts", ContainerPort: 8883},
				{Name: "web", ContainerPort: 18883}, {Name: "metrics", ContainerPort: 9184},
			},
			Env: []corev1.EnvVar{
				{Name: "XMQ_ALLOW_ANONYMOUS", Value: "true"},
				{Name: "XMQ_PERSISTENCE", Value: "true"},
				{Name: "XMQ_REDIS_URI", Value: redisURI},
				{Name: "XMQ_PROMETHEUS", Value: "true"},
				{Name: "XMQ_LOG_FORMAT", Value: "json"},
			},
			// startupProbe holds liveness off until first success: 60×2s = 2min for cold start.
			// timeoutSeconds=2 needed because exporter shares process with broker; under load
			// one second may not suffice and the probe would cut short before response.
			StartupProbe: &corev1.Probe{ProbeHandler: corev1.ProbeHandler{
				HTTPGet: &corev1.HTTPGetAction{Path: "/healthz", Port: intstrFromInt(9184)}},
				PeriodSeconds: 2, TimeoutSeconds: 2, FailureThreshold: 60},
			// Liveness checks only process liveliness and should not depend on lease;
			// otherwise failover of one node would restart the others.
			LivenessProbe: &corev1.Probe{ProbeHandler: corev1.ProbeHandler{
				HTTPGet: &corev1.HTTPGetAction{Path: "/healthz", Port: intstrFromInt(9184)}},
				PeriodSeconds: 10, TimeoutSeconds: 2, FailureThreshold: 3},
			// readiness is the only probe that sees the lease; used for draining before stop.
			ReadinessProbe: &corev1.Probe{ProbeHandler: corev1.ProbeHandler{
				HTTPGet: &corev1.HTTPGetAction{Path: "/readyz", Port: intstrFromInt(9184)}},
				PeriodSeconds: 5, TimeoutSeconds: 2, FailureThreshold: 2},
			VolumeMounts: []corev1.VolumeMount{
				{Name: "config", MountPath: "/etc/xmq"},
				{Name: "extensions", MountPath: "/etc/xmq/xmq_extensions.d"},
			},
			// preStop gives kube-proxy time to remove the pod from rules while it still accepts connections.
			Lifecycle: &corev1.Lifecycle{PreStop: &corev1.LifecycleHandler{Exec: &corev1.ExecAction{Command: []string{"sleep", "10"}}}},
		}
		// The CA Secret holds only ca.crt without cert-manager. With cert-manager
		// it also holds the CA private key (tls.key), which no pod may see: project
		// just tls.crt, which the init container copies as the trust anchor.
		caSource := &corev1.SecretVolumeSource{SecretName: cluster.Spec.CASecret}
		if cluster.Spec.CertManager != nil {
			caSource.Items = []corev1.KeyToPath{{Key: "tls.crt", Path: "tls.crt"}}
		}
		pod.Spec = corev1.PodSpec{
			InitContainers: []corev1.Container{init},
			Containers:     []corev1.Container{main},
			Volumes: []corev1.Volume{
				{Name: "configs", VolumeSource: corev1.VolumeSource{ConfigMap: &corev1.ConfigMapVolumeSource{
					LocalObjectReference: corev1.LocalObjectReference{Name: cluster.Name + "-configs"}}}},
				{Name: "extensions", VolumeSource: corev1.VolumeSource{ConfigMap: &corev1.ConfigMapVolumeSource{
					LocalObjectReference: corev1.LocalObjectReference{Name: cluster.Name + "-extensions"}}}},
				{Name: "ca", VolumeSource: corev1.VolumeSource{Secret: caSource}},
			},
		}
		// Ten of these 45 seconds are preStop's wait for kube-proxy to withdraw the pod; the
		// remaining 35 are what the broker gets to close its own connections on SIGTERM.
		grace := int64(45)
		pod.Spec.TerminationGracePeriodSeconds = &grace
		for i := int32(0); i < replicas; i++ {
			pod.Spec.Volumes = append(pod.Spec.Volumes, corev1.Volume{
				Name: fmt.Sprintf("tls-%d", i),
				VolumeSource: corev1.VolumeSource{Secret: &corev1.SecretVolumeSource{
					SecretName: fmt.Sprintf("%s-%d", cluster.Spec.TLSSecretPrefix, i)}},
			})
		}
		sts.Spec.Template = pod
		sts.Spec.VolumeClaimTemplates = []corev1.PersistentVolumeClaim{{
			ObjectMeta: metav1.ObjectMeta{Name: "config"},
			Spec: corev1.PersistentVolumeClaimSpec{
				AccessModes: []corev1.PersistentVolumeAccessMode{corev1.ReadWriteOnce},
				Resources: corev1.VolumeResourceRequirements{
					Requests: corev1.ResourceList{corev1.ResourceStorage: resourceMustParse("1Gi")},
				},
			},
		}}
		return ctrl.SetControllerReference(cluster, sts, r.Scheme)
	})
	return false, err
}

func (r *XMQClusterReconciler) ensureSetupJob(ctx context.Context, cluster *xmqv1.XMQCluster) error {
	// A Job's pod template is immutable after creation. Create it once; on later reconciles only
	// its status is read by the caller.
	existing := &batchv1.Job{}
	if err := r.Get(ctx, types.NamespacedName{Name: cluster.Name + "-setup", Namespace: cluster.Namespace}, existing); err == nil {
		return nil
	} else if !apierrors.IsNotFound(err) {
		return err
	}

	image := cluster.Spec.Image
	if image == "" {
		image = "alexeyparshin/xmq:" + cluster.Spec.Version
	}
	labels := map[string]string{"app": cluster.Name, "job": "setup"}
	job := &batchv1.Job{ObjectMeta: metav1.ObjectMeta{Name: cluster.Name + "-setup", Namespace: cluster.Namespace}}
	_, err := controllerutil.CreateOrUpdate(ctx, r.Client, job, func() error {
		job.Spec.BackoffLimit = ptr(int32(3))
		container := corev1.Container{
			Name: "setup", Image: image, ImagePullPolicy: corev1.PullIfNotPresent,
			Command: []string{"/bin/sh", "-c"},
			Args: []string{`
set -eu
printf '%s\n' "$XMQ_ADMIN_PASSWORD"  | xmq_server -c /etc/xmq/xmq_server.conf --set-password admin
printf '%s\n' "$XMQ_CLUSTER_PASSWORD" | xmq_server -c /etc/xmq/xmq_server.conf --set-password cluster
`},
			Env: []corev1.EnvVar{
				{Name: "XMQ_ADMIN_PASSWORD", ValueFrom: secretKey(cluster.Spec.CredentialsSecret, "admin")},
				{Name: "XMQ_CLUSTER_PASSWORD", ValueFrom: secretKey(cluster.Spec.CredentialsSecret, "cluster")},
			},
			VolumeMounts: []corev1.VolumeMount{
				{Name: "config", MountPath: "/etc/xmq"},
				{Name: "configs", MountPath: "/config"},
			},
		}
		job.Spec.Template = corev1.PodTemplateSpec{
			ObjectMeta: metav1.ObjectMeta{Labels: labels},
			Spec: corev1.PodSpec{
				RestartPolicy: corev1.RestartPolicyNever,
				InitContainers: []corev1.Container{{
					Name: "config", Image: "alpine:3.20", Command: []string{"/bin/sh", "-c"},
					Args:         []string{"cp /config/xmq-0.conf /etc/xmq/xmq_server.conf"},
					VolumeMounts: container.VolumeMounts,
				}},
				Containers: []corev1.Container{container},
				Volumes: []corev1.Volume{
					{Name: "config", VolumeSource: corev1.VolumeSource{EmptyDir: &corev1.EmptyDirVolumeSource{}}},
					{Name: "configs", VolumeSource: corev1.VolumeSource{ConfigMap: &corev1.ConfigMapVolumeSource{
						LocalObjectReference: corev1.LocalObjectReference{Name: cluster.Name + "-configs"}}}},
				},
			},
		}
		return ctrl.SetControllerReference(cluster, job, r.Scheme)
	})
	return err
}

// syncClusterCredential stores the plain cluster secret used by outgoing links. The broker's
// CLI updates the account hash; this SQL row must contain the same password in plain text.
func (r *XMQClusterReconciler) syncClusterCredential(ctx context.Context, cluster *xmqv1.XMQCluster, databaseURI string) error {
	var secret corev1.Secret
	if err := r.Get(ctx, types.NamespacedName{Name: cluster.Spec.CredentialsSecret, Namespace: cluster.Namespace}, &secret); err != nil {
		return err
	}
	password := string(secret.Data["cluster"])
	if password == "" {
		return fmt.Errorf("credentials secret %s has no cluster key", cluster.Spec.CredentialsSecret)
	}
	// lib/pq requires SSL by default; an external database may be plain HTTP-local.
	dsn := databaseURI
	if !strings.Contains(dsn, "sslmode=") {
		separator := "?"
		if strings.Contains(dsn, "?") {
			separator = "&"
		}
		dsn += separator + "sslmode=disable"
	}
	db, err := sql.Open("postgres", dsn)
	if err != nil {
		return err
	}
	defer db.Close()
	ctx, cancel := context.WithTimeout(ctx, 10*time.Second)
	defer cancel()
	_, err = db.ExecContext(ctx,
		`INSERT INTO xmq_cluster_credential (id, secret) VALUES (1, $1)
		 ON CONFLICT (id) DO UPDATE SET secret = EXCLUDED.secret`, password)
	return err
}

func secretKey(name, key string) *corev1.EnvVarSource {
	return &corev1.EnvVarSource{SecretKeyRef: &corev1.SecretKeySelector{
		LocalObjectReference: corev1.LocalObjectReference{Name: name}, Key: key}}
}

func ptr[T any](v T) *T { return &v }

func intstrFromInt(v int32) intstr.IntOrString { return intstr.FromInt32(v) }

func resourceMustParse(value string) resource.Quantity { return resource.MustParse(value) }

// mapCertificateSecret enqueues every XMQCluster in the Secret's namespace that
// consumes the Secret as its CA Secret or as one of its per-pod certificate
// Secrets. cert-manager renewals and manual Secret replacements then reach the
// reconcile loop, which updates the cert hash annotation and rolls the pods.
func (r *XMQClusterReconciler) mapCertificateSecret(ctx context.Context, obj client.Object) []reconcile.Request {
	secret, ok := obj.(*corev1.Secret)
	if !ok {
		return nil
	}
	var clusters xmqv1.XMQClusterList
	if err := r.Client.List(ctx, &clusters, client.InNamespace(secret.Namespace)); err != nil {
		log.FromContext(ctx).Error(err, "cannot list XMQClusters for Secret", "secret", secret.Name)
		return nil
	}
	var requests []reconcile.Request
	for i := range clusters.Items {
		cluster := &clusters.Items[i]
		if secret.Name == cluster.Spec.CASecret ||
			strings.HasPrefix(secret.Name, cluster.Spec.TLSSecretPrefix+"-") {
			requests = append(requests, reconcile.Request{
				NamespacedName: types.NamespacedName{Namespace: cluster.Namespace, Name: cluster.Name},
			})
		}
	}
	return requests
}

func (r *XMQClusterReconciler) SetupWithManager(mgr ctrl.Manager) error {
	return ctrl.NewControllerManagedBy(mgr).
		For(&xmqv1.XMQCluster{}).
		Owns(&appsv1.StatefulSet{}).
		Owns(&batchv1.Job{}).
		Watches(&corev1.Secret{}, handler.EnqueueRequestsFromMapFunc(r.mapCertificateSecret)).
		Complete(r)
}
