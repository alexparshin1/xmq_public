import React from "react";
import DocumentationIndex from "./DocumentationIndex";
import RequirementsDocumentation from "./RequirementsDocumentation";
import InstallDocumentation from "./InstallDocumentation";
import TuningDocumentation from "./TuningDocumentation";
import SetupDocumentation from "./SetupDocumentation";
import VerifySetupDocumentation from "./VerifySetupDocumentation";
import ListenersDocumentation from "./ListenersDocumentation";
import SSLKeysDocumentation from "./SSLKeysDocumentation";
import PersistenceDocumentation from "./PersistenceDocumentation";
import TestingDocumentation from "./TestingDocumentation";
import PermissionsDocumentation from "./PermissionsDocumentation";
import ExtensionsDocumentation from "./ExtensionsDocumentation";
import UserDatabaseDocumentation from "./UserDatabaseDocumentation";
import LdapDocumentation from "./LdapDocumentation";
import JwtDocumentation from "./JwtDocumentation";
import HttpAuthDocumentation from "./HttpAuthDocumentation";
import WebhookDocumentation from "./WebhookDocumentation";
import IngressPoliciesDocumentation from "./IngressPoliciesDocumentation";
import MosquittoImportDocumentation from "./MosquittoImportDocumentation";
import MqttAddonsDocumentation from "./MqttAddonsDocumentation";
import PrometheusDocumentation from "./PrometheusDocumentation";
import OtlpDocumentation from "./OtlpDocumentation";
import AuditDocumentation from "./AuditDocumentation";
import BackupDocumentation from "./BackupDocumentation";
import ClientControlDocumentation from "./ClientControlDocumentation";
import TraceDiagnosticDocumentation from "./TraceDiagnosticDocumentation";
import SysTopicsDocumentation from "./SysTopicsDocumentation";
import ClusterDocumentation from "./ClusterDocumentation";
import LoadBalancerDocumentation from "./LoadBalancerDocumentation";
import ProxyProtocolDocumentation from "./ProxyProtocolDocumentation";
import UnixDomainSocketDocumentation from "./UnixDomainSocketDocumentation";
import StateQueryDocumentation from "./StateQueryDocumentation";
import SizingDocumentation from "./SizingDocumentation";
import XmqConDocumentation from "./XmqConDocumentation";
import XmqPubDocumentation from "./XmqPubDocumentation";
import XmqQueryDocumentation from "./XmqQueryDocumentation";
import XmqRrDocumentation from "./XmqRrDocumentation";
import XmqSubDocumentation from "./XmqSubDocumentation";
import XmqScnDocumentation from "./XmqScnDocumentation";
import XmqRunnerDocumentation from "./XmqRunnerDocumentation";
import XmqScnClusterDocumentation from "./XmqScnClusterDocumentation";

const screens = {
    index: DocumentationIndex,
    requirements: RequirementsDocumentation,
    install: InstallDocumentation,
    tuning: TuningDocumentation,
    setup: SetupDocumentation,
    "verify-setup": VerifySetupDocumentation,
    listeners: ListenersDocumentation,
    "ssl-keys": SSLKeysDocumentation,
    persistence: PersistenceDocumentation,
    testing: TestingDocumentation,
    permissions: PermissionsDocumentation,
    extensions: ExtensionsDocumentation,
    "user-database": UserDatabaseDocumentation,
    ldap: LdapDocumentation,
    jwt: JwtDocumentation,
    "http-auth": HttpAuthDocumentation,
    webhook: WebhookDocumentation,
    "ingress-policies": IngressPoliciesDocumentation,
    "mqtt-addons": MqttAddonsDocumentation,
    "mosquitto-import": MosquittoImportDocumentation,
    prometheus: PrometheusDocumentation,
    otlp: OtlpDocumentation,
    audit: AuditDocumentation,
    backup: BackupDocumentation,
    "client-control": ClientControlDocumentation,
    "trace-diagnostic": TraceDiagnosticDocumentation,
    "sys-topics": SysTopicsDocumentation,
    cluster: ClusterDocumentation,
    sizing: SizingDocumentation,
    "load-balancer": LoadBalancerDocumentation,
    "proxy-protocol": ProxyProtocolDocumentation,
    "unix-domain-socket": UnixDomainSocketDocumentation,
    "state-query": StateQueryDocumentation,
    cli_con: XmqConDocumentation,
    cli_pub: XmqPubDocumentation,
    cli_rr: XmqRrDocumentation,
    cli_query: XmqQueryDocumentation,
    cli_sub: XmqSubDocumentation,
    cli_scn: XmqScnDocumentation,
    cli_runner: XmqRunnerDocumentation,
    cli_scn_cluster: XmqScnClusterDocumentation
};

export default function Documentation({page = "index"}) {
    const Screen = screens[page];
    return <Screen/>;
}
