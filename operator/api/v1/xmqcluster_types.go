package v1

import (
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
)

// XMQClusterSpec describes the desired broker cluster. Redis and PostgreSQL are external:
// the operator only connects to them, it never creates or manages them.
type XMQClusterSpec struct {
	// Number of broker pods. Stable names and per-pod storage are provided by a StatefulSet.
	// +kubebuilder:validation:Minimum=1
	Replicas int32 `json:"replicas,omitempty"`

	// XMQ version, for example 1.2.1. Used in the image tag and in the record of the cluster.
	// +kubebuilder:validation:Required
	Version string `json:"version"`

	// Image overrides the default alexeyparshin/xmq:<version>.
	Image string `json:"image,omitempty"`

	// RedisURI is the shared runtime storage, for example redis://redis:6379/0.
	RedisURI string `json:"redisURI"`

	// DatabaseURI is the shared PostgreSQL configuration/accounts database.
	// It is passed to the broker verbatim; protect it with Kubernetes RBAC.
	DatabaseURI string `json:"databaseURI"`

	// CASecret names a Secret with a ca.crt key, signed by the common CA.
	// With certManager set it is the CA Secret cert-manager fills with the CA
	// certificate (tls.crt) and key (tls.key); the pods mount only tls.crt.
	CASecret string `json:"caSecret"`

	// TLSSecretPrefix is followed by -0, -1, ... Each Secret has node.crt and
	// node.key; with certManager set cert-manager fills them with tls.crt and
	// tls.key instead.
	TLSSecretPrefix string `json:"tlsSecretPrefix"`

	// CredentialsSecret has keys "admin" and "cluster" with the two passwords.
	CredentialsSecret string `json:"credentialsSecret"`

	// EnablePersistence turns on persistence in every broker. Defaults to true.
	EnablePersistence *bool `json:"enablePersistence,omitempty"`

	// CertManager makes cert-manager issue the TLS material instead of requiring
	// the caSecret and tlsSecretPrefix Secrets to exist up front. The operator
	// creates a CA Certificate into caSecret, a namespace Issuer backed by that
	// CA, and one Certificate per broker pod; the pods wait until cert-manager
	// has written the key pairs before they start.
	CertManager *CertManagerOptions `json:"certManager,omitempty"`
}

// CertManagerOptions configures cert-manager-issued certificates. cert-manager
// must be installed in the cluster; the operator does not install it.
type CertManagerOptions struct {
	// IssuerKind is Issuer (default) or ClusterIssuer.
	// +kubebuilder:validation:Enum=Issuer;ClusterIssuer
	// +kubebuilder:default=Issuer
	IssuerKind string `json:"issuerKind,omitempty"`

	// IssuerName names the Issuer (or ClusterIssuer when IssuerKind is
	// ClusterIssuer) that signs the CA Certificate. The pod Certificates are
	// signed by the Issuer the operator derives from that CA.
	// +kubebuilder:validation:Required
	IssuerName string `json:"issuerName"`

	// IssuerGroup is the API group of the issuer object. Defaults to
	// cert-manager.io.
	IssuerGroup string `json:"issuerGroup,omitempty"`
}

// XMQClusterStatus reports what the operator has achieved.
type XMQClusterStatus struct {
	// Conditions: Ready and SetupComplete.
	Conditions []metav1.Condition `json:"conditions,omitempty"`

	ReadyReplicas      int32 `json:"readyReplicas,omitempty"`
	ObservedGeneration int64 `json:"observedGeneration,omitempty"`
}

// +kubebuilder:object:root=true
// +kubebuilder:subresource:status
// +kubebuilder:resource:shortName=xmq

type XMQCluster struct {
	metav1.TypeMeta   `json:",inline"`
	metav1.ObjectMeta `json:"metadata,omitempty"`

	Spec   XMQClusterSpec   `json:"spec,omitempty"`
	Status XMQClusterStatus `json:"status,omitempty"`
}

// +kubebuilder:object:root=true

type XMQClusterList struct {
	metav1.TypeMeta `json:",inline"`
	metav1.ListMeta `json:"metadata,omitempty"`
	Items           []XMQCluster `json:"items"`
}

func init() { SchemeBuilder.Register(&XMQCluster{}, &XMQClusterList{}) }
