package main

import (
	"flag"
	"fmt"
	"os"

	certmanagerv1 "github.com/cert-manager/cert-manager/pkg/apis/certmanager/v1"
	"k8s.io/apimachinery/pkg/runtime"
	clientgoscheme "k8s.io/client-go/kubernetes/scheme"
	ctrl "sigs.k8s.io/controller-runtime"
	"sigs.k8s.io/controller-runtime/pkg/client"
	"sigs.k8s.io/controller-runtime/pkg/healthz"
	"sigs.k8s.io/controller-runtime/pkg/log/zap"
	metricsserver "sigs.k8s.io/controller-runtime/pkg/metrics/server"

	xmqv1 "xmq.sptk.net/operator/api/v1"
	"xmq.sptk.net/operator/controllers"
)

func main() {
	var metricsAddr, probeAddr string
	var enableLeaderElection bool
	flag.StringVar(&metricsAddr, "metrics-bind-address", ":8080", "metrics endpoint")
	flag.StringVar(&probeAddr, "health-probe-bind-address", ":8081", "health probe endpoint")
	flag.BoolVar(&enableLeaderElection, "leader-elect", false, "enable leader election")
	opts := zap.Options{Development: true}
	opts.BindFlags(flag.CommandLine)
	flag.Parse()

	ctrl.SetLogger(zap.New(zap.UseFlagOptions(&opts)))

	scheme := runtime.NewScheme()
	if err := clientgoscheme.AddToScheme(scheme); err != nil {
		fmt.Fprintf(os.Stderr, "cannot add the client-go scheme: %v\n", err)
		os.Exit(1)
	}
	if err := xmqv1.AddToScheme(scheme); err != nil {
		fmt.Fprintf(os.Stderr, "cannot add the XMQCluster scheme: %v\n", err)
		os.Exit(1)
	}
	// The cert-manager scheme is always registered: spec.certManager may be
	// absent on one cluster and present on another, and the manager cannot know
	// ahead of time whether a Certificate object will be requested.
	if err := certmanagerv1.AddToScheme(scheme); err != nil {
		fmt.Fprintf(os.Stderr, "cannot add the cert-manager scheme: %v\n", err)
		os.Exit(1)
	}

	mgr, err := ctrl.NewManager(ctrl.GetConfigOrDie(), ctrl.Options{
		Scheme:                 scheme,
		Metrics:                metricsserver.Options{BindAddress: metricsAddr},
		HealthProbeBindAddress: probeAddr,
		LeaderElection:         enableLeaderElection,
		LeaderElectionID:       "xmq-operator.xmq.sptk.net",
	})
	if err != nil {
		os.Exit(1)
	}

	// The XMQCluster is read straight from the API server, not from the
	// manager's informer cache: a stored spec.certManager was observed to come
	// back with empty fields through the cached client while a direct Get
	// returned it intact (cause not isolated). The object is small and read
	// once per reconcile, so the extra API call is cheap.
	directClient, err := client.New(mgr.GetConfig(), client.Options{Scheme: scheme})
	if err != nil {
		fmt.Fprintf(os.Stderr, "cannot create the direct client: %v\n", err)
		os.Exit(1)
	}

	if err := (&controllers.XMQClusterReconciler{
		Client: mgr.GetClient(),
		Scheme: mgr.GetScheme(),
		Direct: directClient,
	}).SetupWithManager(mgr); err != nil {
		os.Exit(1)
	}

	if err := mgr.AddHealthzCheck("healthz", healthz.Ping); err != nil {
		os.Exit(1)
	}
	if err := mgr.AddReadyzCheck("readyz", healthz.Ping); err != nil {
		os.Exit(1)
	}
	if err := mgr.Start(ctrl.SetupSignalHandler()); err != nil {
		os.Exit(1)
	}
}
